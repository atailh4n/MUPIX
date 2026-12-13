#ifndef ARCH_VIRTIO_BLK_H
#define ARCH_VIRTIO_BLK_H

/*
 * virtio-blk driver on the virtio-mmio transport.
 *
 * virtio_blk_init() walks the "virtio,mmio" nodes under /soc, probes each,
 * registers every block device with the generic block layer and prints one
 * line per device.  It returns the number of block devices found and
 * prints "[--] virtio: no block device" when there are none.
 */
int virtio_blk_init(void);

#endif /* ARCH_VIRTIO_BLK_H */
