#ifndef AHCI_H
#define AHCI_H

#include "boot_info.h"

/* ---------- PCI ---------- */
#define AHCI_PCI_CLASS    0x01
#define AHCI_PCI_SUBCLASS 0x06
#define AHCI_PCI_PROGIF   0x01

/* ---------- AHCI MMIO registers (offsets from ABAR) ---------- */
#define AHCI_CAP        0x00
#define AHCI_GHC        0x04
#define AHCI_IS         0x08
#define AHCI_PI         0x0C
#define AHCI_VS         0x10
#define AHCI_CCC_CTL    0x14
#define AHCI_CCC_PORTS  0x18
#define AHCI_EM_LOC     0x1C
#define AHCI_EM_CTL     0x20
#define AHCI_CAP2       0x24
#define AHCI_BOHC       0x28

/* GHC bits */
#define AHCI_GHC_HR     (1u << 0)   /* HBA Reset */
#define AHCI_GHC_IE     (1u << 1)   /* Interrupt Enable */
#define AHCI_GHC_AE     (1u << 31)  /* AHCI Enable */

/* Port registers (base + 0x100 + port*0x80) */
#define AHCI_PORT_BASE      0x100
#define AHCI_PORT_SIZE      0x80

#define AHCI_PxCLB      0x00
#define AHCI_PxCLBU     0x04
#define AHCI_PxFB       0x08
#define AHCI_PxFBU      0x0C
#define AHCI_PxIS       0x10
#define AHCI_PxIE       0x14
#define AHCI_PxCMD      0x18
#define AHCI_PxTFD      0x20
#define AHCI_PxSIG      0x24
#define AHCI_PxSSTS     0x28
#define AHCI_PxSCTL     0x2C
#define AHCI_PxSERR     0x30
#define AHCI_PxSACT     0x34
#define AHCI_PxCI       0x38
#define AHCI_PxSNTF     0x3C
#define AHCI_PxFBS      0x40

/* PxCMD bits */
#define AHCI_PxCMD_ST       (1u << 0)
#define AHCI_PxCMD_SUD      (1u << 1)
#define AHCI_PxCMD_POD      (1u << 2)
#define AHCI_PxCMD_CLO      (1u << 3)
#define AHCI_PxCMD_FRE      (1u << 4)
#define AHCI_PxCMD_FR       (1u << 14)
#define AHCI_PxCMD_CR       (1u << 15)

/* PxTFD bits */
#define AHCI_PxTFD_BSY      (1u << 7)
#define AHCI_PxTFD_DRQ      (1u << 3)
#define AHCI_PxTFD_ERR      (1u << 0)

/* PxSSTS DET values */
#define AHCI_SSTS_DET_NONE      0
#define AHCI_SSTS_DET_PRESENT   1
#define AHCI_SSTS_DET_READY     3

/* PxSIG values */
#define AHCI_SIG_ATA    0x00000101
#define AHCI_SIG_ATAPI  0xEB140101
#define AHCI_SIG_SEMB   0xC33C0101
#define AHCI_SIG_PM     0x96690101

/* ---------- Command list / FIS ---------- */
/* Command Header (32 bytes) — то, что лежит в Command List */
typedef struct {
    uint16_t cfl;       /* bits 0..4 = CFL (в DWORD'ах), bits 5..15 flags */
    uint16_t prdtl;     /* Physical Region Descriptor Table Length (entries) */
    uint32_t prdbc;     /* PRD Byte Count (read back) */
    uint32_t ctba;      /* Command Table Base Address low */
    uint32_t ctbau;     /* Command Table Base Address high */
    uint32_t reserved[4];
} __attribute__((packed)) ahci_cmd_header_t;

/* Physical Region Descriptor entry (16 bytes) */
typedef struct {
    uint32_t dba;       /* Data Base Address low */
    uint32_t dbau;      /* Data Base Address high */
    uint32_t reserved;
    uint32_t dbc;       /* Data Byte Count (bits 21:0), bit 31 = I (interrupt) */
} __attribute__((packed)) ahci_prdt_entry_t;

/* Command Table (одна на слот) */
typedef struct {
    uint8_t  cfis[64];              /* Command FIS */
    uint8_t  acmd[16];              /* ATAPI command */
    uint8_t  reserved[48];
    ahci_prdt_entry_t prdt[8];      /* PRDT entries */
} __attribute__((packed)) ahci_cmd_table_t;

/* FIS Register H2D (Host to Device) */
typedef struct {
    uint8_t  fis_type;      /* 0x27 */
    uint8_t  pmport:4;
    uint8_t  reserved0:3;
    uint8_t  c:1;           /* 1 = command */
    uint8_t  command;
    uint8_t  featurel;
    uint8_t  lba0;
    uint8_t  lba1;
    uint8_t  lba2;
    uint8_t  device;
    uint8_t  lba3;
    uint8_t  lba4;
    uint8_t  lba5;
    uint8_t  featureh;
    uint8_t  countl;
    uint8_t  counth;
    uint8_t  icc;
    uint8_t  control;
    uint8_t  reserved1[4];
} __attribute__((packed)) fis_h2d_t;

/* ATA commands */
#define ATA_CMD_READ_DMA_EXT   0x25
#define ATA_CMD_WRITE_DMA_EXT  0x35
#define ATA_CMD_IDENTIFY       0xEC
#define ATA_CMD_FLUSH_CACHE    0xE7

/* FIS type */
#define FIS_TYPE_H2D_REGISTER  0x27

#define AHCI_MAX_PORTS 32
#define AHCI_MAX_DISKS 16

/* Коды ошибок */
#define AHCI_OK           0
#define AHCI_ERR_GENERIC  (-1)
#define AHCI_ERR_NODEV    (-2)
#define AHCI_ERR_TIMEOUT  (-3)
#define AHCI_ERR_IO       (-4)

typedef struct {
    int      present;
    int      port;
    uint64_t sectors;      /* число 512-байтных секторов */
    uint32_t sector_size;  /* 512 */
    uint16_t signature;
    int      atapi;
    char     model[41];
    char     serial[21];
    char     firmware[9];
    /* физические адреса структур */
    uint64_t clb_phys;
    uint64_t fb_phys;
    uint64_t cmd_table_phys;
    uint64_t data_buf_phys;
    void    *cmd_table_virt;
    void    *data_buf_virt;
} ahci_disk_t;

/* ---------- Публичное API ---------- */
int  ahci_init(void);
int  ahci_read(ahci_disk_t *d, uint64_t lba, uint32_t count, void *buf);
int  ahci_write(ahci_disk_t *d, uint64_t lba, uint32_t count, const void *buf);
int  ahci_flush(ahci_disk_t *d);
ahci_disk_t *ahci_get_disk(int index);
int  ahci_get_disk_count(void);
void ahci_dump(void);

#endif /* AHCI_H */