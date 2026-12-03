#ifndef QCA9377_H
#define QCA9377_H

#include "boot_info.h"

#define QCA9377_VENDOR_ID    0x168C
#define QCA9377_DEVICE_ID    0x0042

#define QCA9377_OK           0
#define QCA9377_ERR_NO_DEV  -1
#define QCA9377_ERR_BAR     -2
#define QCA9377_ERR_WAKE    -3
#define QCA9377_ERR_FW_FILE -4
#define QCA9377_ERR_NOMEM   -5

typedef struct {
    int present;
    u8  bus;
    u8  dev;
    u8  func;
    u8  rev_id;

    u64 bar0_phys;
    u64 bar0_size;
    volatile u8* mmio;

    u32 chip_id;

    // Физически непрерывный DMA-буфер с прочитанным fw5.bin
    void* fw_buf;
    u64   fw_size;
    u64   fw_pages;
} qca9377_dev_t;

int qca9377_init(void);
const qca9377_dev_t* qca9377_get_dev(void);

#endif // QCA9377_H