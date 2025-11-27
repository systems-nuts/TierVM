#ifndef _LINUX_VIRTIO_MEMSPLIT_H
#define _LINUX_VIRTIO_MEMSPLIT_H

#include <linux/types.h>

typedef void (*virtio_memsplit_on_gpa_tier_received_callback_t)(phys_addr_t base, size_t size, int target_tier);

void register_on_gpa_tier_received(virtio_memsplit_on_gpa_tier_received_callback_t f);
void unregister_on_gpa_tier_received(void);

#endif  // _LINUX_VIRTIO_MEMSPLIT_H
