#include <linux/mm.h>
#include <linux/memory.h>
#include <linux/numa.h>
#include <linux/memblock.h>
#include <linux/spinlock.h>
#include <linux/page-flags.h>
#include <linux/mmzone.h>
#include <linux/compaction.h>
#include <linux/pageblock-flags.h>
#include <linux/page_ext.h>
#include <linux/workqueue.h>
#include <linux/slab.h>

#include "libra.h"
#include "../internal.h"

struct zone_migrate_ctx {
    struct zone *old_zone;
    struct zone *new_zone;
    unsigned long start_pfn;
    unsigned long end_pfn;
    unsigned long node_start_pfn;
    struct free_area *area;
};

void pgdat_resize_lock(struct pglist_data *pgdat, unsigned long *flags)
{
	spin_lock_irqsave(&pgdat->node_size_lock, *flags);
}
static inline
void pgdat_resize_unlock(struct pglist_data *pgdat, unsigned long *flags)
{
	spin_unlock_irqrestore(&pgdat->node_size_lock, *flags);
}

static int prepare_zone_migration(int old_nid, int new_nid,
                                unsigned long start_pfn,
                                unsigned long nr_pages)
{
    unsigned long node_start_pfn;
    struct zone *old_zone, *new_zone;
    unsigned long flags;
    unsigned long section_nr;
    struct mem_section *ms;

#ifdef CONFIG_SPARSEMEM
    for_each_mem_section_in_range(section_nr, start_pfn, start_pfn + nr_pages) {
        ms = __nr_to_section(section_nr); 
        ms->node_id = new_nid;
    }
#endif

    node_start_pfn = NODE_DATA(old_nid)->node_start_pfn;
    old_zone = page_zone(pfn_to_page(start_pfn));
    new_zone = NODE_DATA(new_nid)->node_zones + page_zonenum(pfn_to_page(start_pfn)); // FIXME: Not always ZONE_NORMAL
    
    spin_lock_irqsave(&old_zone->lock, flags);
    spin_lock(&new_zone->lock);
    
    old_zone->present_pages -= nr_pages;
    new_zone->present_pages += nr_pages;
    
    old_zone->zone_pgdat->node_present_pages -= nr_pages;
    new_zone->zone_pgdat->node_present_pages += nr_pages;
    
    spin_unlock(&new_zone->lock);
    spin_unlock_irqrestore(&old_zone->lock, flags);
    
    return 0;
}

struct page_migrate_work {
    struct work_struct work;
    struct page *page;
    struct zone *new_zone;
    struct zone_migrate_ctx *ctx;
};

static void page_migrate_worker(struct work_struct *work)
{
    struct page_migrate_work *mwork = 
        container_of(work, struct page_migrate_work, work);
    
    folio_wait_writeback_killable(page_folio(mwork->page));
    set_page_node(mwork->page, zone_to_nid(mwork->new_zone));
    kfree(mwork);
}

static void migrate_non_free_page(struct page *page, struct zone_migrate_ctx *ctx)
{
    if (page_count(page) > 0) {
        struct page_migrate_work *mwork;
        
        mwork = kmalloc(sizeof(*mwork), GFP_KERNEL);
        if (!mwork)
            return;
            
        INIT_WORK(&mwork->work, page_migrate_worker);
        mwork->page = page;
        mwork->ctx = ctx;
        mwork->new_zone = ctx->new_zone;
        
        schedule_work(&mwork->work);
    }
}

#define FPI_NONE		((__force fpi_t)0)

#if 0
static void move_pages_between_zones(struct zone_migrate_ctx *ctx)
{
    unsigned long pfn;
    unsigned long flags;
    LIST_HEAD(source_list);

    for (pfn = ctx->start_pfn; pfn < ctx->end_pfn; pfn += pageblock_nr_pages) {
        if (!pfn_valid(pfn))
            continue;

        struct page *page = pfn_to_page(pfn);
        int migratetype = get_pageblock_migratetype(page);
        
        isolate_single_pageblock(pfn, 0, GFP_KERNEL, false, false, migratetype);

        spin_lock_irqsave(&ctx->old_zone->lock, flags);
        spin_lock(&ctx->new_zone->lock);

        while (!list_empty(&source_list)) {
            struct page *page = list_first_entry(&source_list, struct page, lru);
            list_del(&page->lru);

            if (PageBuddy(page)) {
                int order = buddy_order(page);
                __kernel_unpoison_pages(page, 1 << order);
                del_page_from_free_list(page, ctx->old_zone, order, migratetype);
                set_page_node(page, zone_to_nid(ctx->new_zone));
                __kernel_poison_pages(page, 1 << order);
                add_to_free_list(page, ctx->new_zone, order, migratetype, false);
                
                __mod_zone_page_state(ctx->old_zone, NR_FREE_PAGES, -(1UL << order));
                __mod_zone_page_state(ctx->new_zone, NR_FREE_PAGES, 1UL << order);
            } else {
                __kernel_unpoison_pages(page, 1);
                migrate_non_free_page(page, ctx);
                __kernel_poison_pages(page, 1);
            }
        }

        spin_unlock(&ctx->new_zone->lock);
        spin_unlock_irqrestore(&ctx->old_zone->lock, flags);

        putback_movable_pages(&source_list);
    }
}
#endif

static void move_pages_between_zones(struct zone_migrate_ctx *ctx)
{
    unsigned long pfn;
    int order;
    unsigned long flags;
    
    spin_lock_irqsave(&ctx->old_zone->lock, flags);
    spin_lock(&ctx->new_zone->lock);
    
    for (pfn = ctx->start_pfn; pfn < ctx->end_pfn; pfn++) {
        struct page *page = pfn_to_page(pfn);
        
        if (!pfn_valid(pfn))
            continue;
                    
        if (PageBuddy(page)) {
            unsigned long start_pfn = pfn;
            order = buddy_order(page);
            
            // Check if we're part of a larger buddy block
            unsigned long buddy_pfn = find_large_buddy(start_pfn);
            if (buddy_pfn != start_pfn) {
                struct page *buddy = pfn_to_page(buddy_pfn);
                order = buddy_order(buddy);
                
                del_page_from_free_list(buddy, ctx->old_zone, order, 
                                    get_pageblock_migratetype(buddy));
                split_large_buddy(ctx->old_zone, buddy, buddy_pfn, order, FPI_NONE);
            } else if (order > pageblock_order) {
                // We're the head of a large buddy block
                del_page_from_free_list(page, ctx->old_zone, order,
                                    get_pageblock_migratetype(page));
                split_large_buddy(ctx->old_zone, page, pfn, order, FPI_NONE);
            }
            
            // Now handle the correctly sized block
            order = buddy_order(page);
            del_page_from_free_list(page, ctx->old_zone, order, get_pageblock_migratetype(page));
            set_page_node(page, zone_to_nid(ctx->new_zone));
            add_to_free_list(page, ctx->new_zone, order, get_pageblock_migratetype(page), false);
            
            __mod_zone_page_state(ctx->old_zone, NR_FREE_PAGES, -(1UL << order));
            __mod_zone_page_state(ctx->new_zone, NR_FREE_PAGES, 1UL << order);
            pfn += (1UL << order) - 1;
        } else {
            migrate_non_free_page(page, ctx);
        }
    }
    
    spin_unlock(&ctx->new_zone->lock);
    spin_unlock_irqrestore(&ctx->old_zone->lock, flags);
}

static void update_zone_metadata(struct zone *zone, 
                               unsigned long nr_pages,
                               bool is_add)
{
    unsigned long flags;
    
    spin_lock_irqsave(&zone->lock, flags);
    
    if (is_add) {
        atomic_long_add(nr_pages, &zone->managed_pages);
        zone->spanned_pages += nr_pages;
    } else {
        atomic_long_sub(nr_pages, &zone->managed_pages);
        zone->spanned_pages -= nr_pages;
    }
    
    zone->_watermark[WMARK_MIN] = min_wmark_pages(zone);
    zone->_watermark[WMARK_LOW] = low_wmark_pages(zone);
    zone->_watermark[WMARK_HIGH] = high_wmark_pages(zone);
    
    spin_unlock_irqrestore(&zone->lock, flags);
}

int migrate_zone_range(int old_nid, int new_nid,
                      unsigned long start_pfn,
                      unsigned long nr_pages)
{
    struct zone_migrate_ctx ctx;
    int ret;

    /* Basic parameter validation */
    if (!node_online(old_nid) || !node_online(new_nid)) {
        pr_err("libra: source or destination node offline\n");
        return -EINVAL;
    }

    if (old_nid == new_nid) {
        pr_info("libra: source and destination nodes are the same\n");
        return 0;
    }

    if (!nr_pages || !start_pfn) {
        pr_err("libra: invalid page count or start PFN\n");
        return -EINVAL;
    }

    /* Validate PFN range */
    if (!pfn_valid(start_pfn) || !pfn_valid(start_pfn + nr_pages - 1)) {
        pr_err("libra: invalid PFN range [%lu-%lu]\n", 
               start_pfn, start_pfn + nr_pages - 1);
        return -EINVAL;
    }

#ifdef CONFIG_SPARSEMRM
    if (!IS_ALIGNED(start_pfn, PAGES_PER_SECTION) ||
        !IS_ALIGNED(nr_pages, PAGES_PER_SECTION)) {
        pr_err("libra: range must be section aligned\n");
        return -EINVAL;
    }
#endif
    

    /* Verify node ownership of pages */
#if 0
    if (pfn_to_nid(start_pfn) != old_nid) {
        pr_err("libra: start PFN %lu does not belong to node %d\n", 
               start_pfn, old_nid);
        return -EINVAL;
    }
#endif

    /* Lock memory hotplug operations */
    mem_hotplug_begin();
    
    ret = prepare_zone_migration(old_nid, new_nid, start_pfn, nr_pages);
    if (ret) {
        pr_err("libra: failed to prepare zone migration\n");
        goto out;
    }
        
    ctx.start_pfn = start_pfn;
    ctx.end_pfn = start_pfn + nr_pages;
    ctx.old_zone = page_zone(pfn_to_page(start_pfn));
    ctx.new_zone = NODE_DATA(new_nid)->node_zones + page_zonenum(pfn_to_page(start_pfn));
    
    move_pages_between_zones(&ctx);
    
    update_zone_metadata(ctx.old_zone, nr_pages, false);
    update_zone_metadata(ctx.new_zone, nr_pages, true);
    
out:
    mem_hotplug_done();
    return ret;
}
EXPORT_SYMBOL(migrate_zone_range);

