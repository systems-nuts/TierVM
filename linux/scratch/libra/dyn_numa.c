#include <linux/mm.h>
#include <linux/mmzone.h>
#include <linux/memblock.h>
#include <linux/numa.h>
#include <linux/kernel.h>
#include <linux/module.h>

/* Module parameters */
static unsigned long start_pfn;
module_param(start_pfn, ulong, 0644);
MODULE_PARM_DESC(start_pfn, "Starting page frame number of the memory range");

static unsigned long size_pages; 
module_param(size_pages, ulong, 0644);
MODULE_PARM_DESC(size_pages, "Size in pages of the memory range");

static int target_nid = -1;
module_param(target_nid, int, 0644);
MODULE_PARM_DESC(target_nid, "Target NUMA node ID");

static int merge_target_zone = -1;
module_param(merge_target_zone, int, 0644);
MODULE_PARM_DESC(merge_target_zone, "Target zone index for merging (-1 for no merging)");

/* Zone management structures */
static struct zone *dynamic_zone;
static bool is_merged = false;

/* Forward declarations */
static int merge_with_existing_zone(struct zone *source_zone, int target_zone_idx);
static void merge_pageset(struct zone *source_zone, struct zone *target_zone);
static void move_pfn_range_to_zone(struct zone *zone, unsigned long start_pfn,
                                  unsigned long nr_pages, struct pglist_data *pgdat);
static void return_pfn_range_to_original_zone(struct zone *zone);

static int __init create_dynamic_zone(void)
{
    unsigned long start_addr, end_addr;
    struct pglist_data *pgdat;
    int ret;
    
    /* Parameter validation */
    if (!start_pfn || !size_pages || target_nid < 0) {
        pr_err("Invalid parameters\n");
        return -EINVAL;
    }

    /* Validate target NUMA node */
    if (target_nid >= nr_node_ids || !node_online(target_nid)) {
        pr_err("Invalid target NUMA node %d\n", target_nid);
        return -EINVAL;
    }

    start_addr = pfn_to_phys(start_pfn);
    end_addr = pfn_to_phys(start_pfn + size_pages);

    /* Check if memory range is available */
    if (memblock_is_region_memory(start_addr, size_pages << PAGE_SHIFT)) {
        pr_err("Memory region already in use\n");
        return -EBUSY;
    }

    /* Get target node's pgdat */
    pgdat = NODE_DATA(target_nid);
    if (!pgdat) {
        pr_err("Cannot find pgdat for node %d\n", target_nid);
        return -EINVAL;
    }

    /* Allocate new zone structure */
    dynamic_zone = kzalloc(sizeof(struct zone), GFP_KERNEL);
    if (!dynamic_zone) {
        pr_err("Failed to allocate zone structure\n");
        return -ENOMEM;
    }

    /* Initialize zone */
    zone_init_free_lists(dynamic_zone);
    dynamic_zone->zone_pgdat = pgdat;
    dynamic_zone->zone_start_pfn = start_pfn;
    dynamic_zone->spanned_pages = size_pages;
    dynamic_zone->present_pages = size_pages;
    strncpy(dynamic_zone->name, "DYNAMIC", ZONE_MAX_NAME_LENGTH);

    /* Add memory pages to new zone */
    move_pfn_range_to_zone(dynamic_zone, start_pfn, size_pages, pgdat);

    /* Perform zone merging if requested */
    if (merge_target_zone >= 0) {
        ret = merge_with_existing_zone(dynamic_zone, merge_target_zone);
        if (ret) {
            pr_err("Failed to merge zones\n");
            cleanup_dynamic_zone();
            return ret;
        }
        is_merged = true;
    }

    pr_info("Successfully created dynamic zone on node %d\n", target_nid);
    return 0;
}

/* Helper function to merge zones */
static int merge_with_existing_zone(struct zone *source_zone, int target_zone_idx)
{
    struct zone *target_zone;
    struct pglist_data *pgdat = NODE_DATA(target_nid);
    unsigned long pfn;
    
    /* Validate target zone index */
    if (target_zone_idx >= MAX_NR_ZONES) {
        pr_err("Invalid target zone index\n");
        return -EINVAL;
    }
    
    target_zone = &pgdat->node_zones[target_zone_idx];
    if (!target_zone) {
        pr_err("Target zone not found\n");
        return -EINVAL;
    }

    /* Update target zone statistics */
    target_zone->present_pages += source_zone->present_pages;
    target_zone->spanned_pages += source_zone->spanned_pages;
    
    /* Move pages to target zone */
    for (pfn = source_zone->zone_start_pfn;
         pfn < source_zone->zone_start_pfn + source_zone->spanned_pages;
         pfn++) {
        struct page *page = pfn_to_page(pfn);
        
        /* Remove from source zone's free lists */
        if (PageBuddy(page)) {
            int order = page_order(page);
            __ClearPageBuddy(page);
            rmv_page_order(page);
            source_zone->free_area[order].nr_free--;
        }
        
        /* Update page zone information */
        page->flags &= ~(~0UL << ZONES_SHIFT);
        page->flags |= target_zone_idx;
        
        /* Add to target zone's free lists */
        __free_pages(page, 0);
    }

    /* Merge zone watermarks */
    for (int i = 0; i < MAX_NR_ZONES; i++) {
        target_zone->watermark[i] += source_zone->watermark[i];
    }
    
    /* Merge per-cpu pagesets */
    merge_pageset(source_zone, target_zone);

    pr_info("Successfully merged zone %s into zone %s\n",
            source_zone->name, target_zone->name);
    return 0;
}

/* Helper function to merge pagesets */
static void merge_pageset(struct zone *source_zone, struct zone *target_zone)
{
    int cpu;
    
    for_each_possible_cpu(cpu) {
        struct per_cpu_pageset *source_pset = per_cpu_ptr(source_zone->pageset, cpu);
        struct per_cpu_pageset *target_pset = per_cpu_ptr(target_zone->pageset, cpu);
        
        /* Merge batch sizes and high watermarks */
        target_pset->batch += source_pset->batch;
        target_pset->high += source_pset->high;
        
        /* Merge pcp statistics */
        target_pset->pcp.count += source_pset->pcp.count;
        
        /* Reset source pageset */
        source_pset->pcp.count = 0;
        source_pset->high = 0;
        source_pset->batch = 0;
    }
}

/* Helper function to move pages to new zone */
static void move_pfn_range_to_zone(struct zone *zone, unsigned long start_pfn,
                                  unsigned long nr_pages, struct pglist_data *pgdat)
{
    unsigned long pfn;
    struct page *page;

    for (pfn = start_pfn; pfn < start_pfn + nr_pages; pfn++) {
        page = pfn_to_page(pfn);
        /* Update page's node and zone information */
        page->flags &= ~(~0UL << ZONES_SHIFT);
        page->flags |= zone_idx(zone);
        set_page_node(page, target_nid);
        
        /* Add page to zone's free lists */
        __free_pages(page, 0);
    }

    /* Update zone statistics */
    zone_statistics(zone, nr_pages);
}

/* Helper function to return pages to original zone */
static void return_pfn_range_to_original_zone(struct zone *zone)
{
    unsigned long pfn;
    struct page *page;
    int original_nid;

    for (pfn = zone->zone_start_pfn; 
         pfn < zone->zone_start_pfn + zone->spanned_pages; pfn++) {
        page = pfn_to_page(pfn);
        
        /* Find original NUMA node */
        original_nid = early_pfn_to_nid(pfn);
        
        /* Restore original node and zone information */
        page->flags &= ~(~0UL << ZONES_SHIFT);
        page->flags |= zone_idx(NODE_DATA(original_nid)->node_zones);
        set_page_node(page, original_nid);
    }
}

/* Cleanup function */
static void __exit cleanup_dynamic_zone(void)
{
    /* Skip page cleanup if zone was merged */
    if (is_merged) {
        pr_info("Zone was merged, skipping page cleanup\n");
        return;
    }

    if (dynamic_zone) {
        return_pfn_range_to_original_zone(dynamic_zone);
        kfree(dynamic_zone);
        pr_info("Cleaned up dynamic zone\n");
    }
}

module_init(create_dynamic_zone);
module_exit(cleanup_dynamic_zone);

MODULE_LICENSE("GPL");
MODULE_AUTHOR("Jiaxun Yang <jiaxun.yang@flygoat.com>");
MODULE_DESCRIPTION("Dynamic NUMA Zone Management Module");
