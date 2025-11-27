#ifndef _LIBRA_H
#define _LIBRA_H

#include <linux/types.h>
#include <linux/mm.h>

extern int migrate_zone_range(int old_nid, int new_nid,
                      unsigned long start_pfn,
                      unsigned long nr_pages);

#endif
