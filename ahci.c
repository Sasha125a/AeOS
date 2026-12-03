// ahci.c — Реализация AHCI/SATA драйвера для AeOS
#include "ahci.h"
#include "paging.h"
#include "uart.h"

// ======================= Типы (дублируем, чтобы не зависеть от ahci.h) =======================
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef unsigned long long uptr;

// ======================= Вспомогательные in/out =======================
static inline void outl(u16 port, u32 val) {
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline u32 inl(u16 port) {
    u32 ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}
static inline void outb(u16 port, u8 val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}
static inline u8 inb(u16 port) {
    u8 ret;
    __asm__ volatile ("inb %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

// ======================= PCI Config Space =======================
#define PCI_CONFIG_ADDR 0xCF8
#define PCI_CONFIG_DATA 0xCFC

static u32 pci_read32(u8 bus, u8 dev, u8 func, u8 off) {
    u32 addr = 0x80000000u
             | ((u32)bus  << 16)
             | ((u32)dev  << 11)
             | ((u32)func << 8)
             | (off & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    return inl(PCI_CONFIG_DATA);
}
static void pci_write32(u8 bus, u8 dev, u8 func, u8 off, u32 val) {
    u32 addr = 0x80000000u
             | ((u32)bus  << 16)
             | ((u32)dev  << 11)
             | ((u32)func << 8)
             | (off & 0xFC);
    outl(PCI_CONFIG_ADDR, addr);
    outl(PCI_CONFIG_DATA, val);
}

// ======================= AHCI HBA регистры =======================
#define HBA_CAP        0x00
#define HBA_GHC        0x04
#define HBA_IS         0x08
#define HBA_PI         0x0C
#define HBA_VS         0x10
#define HBA_CCC_CTL    0x14
#define HBA_CCC_PORTS  0x18
#define HBA_EM_LOC     0x1C
#define HBA_EM_CTL     0x20
#define HBA_CAP2       0x24
#define HBA_BOHC       0x28

#define GHC_HR         (1u << 0)
#define GHC_IE         (1u << 1)
#define GHC_AE         (1u << 31)

// ======================= Port регистры =======================
#define PORT_CLB       0x00
#define PORT_CLBU      0x04
#define PORT_FB        0x08
#define PORT_FBU       0x0C
#define PORT_IS        0x10
#define PORT_IE        0x14
#define PORT_CMD       0x18
#define PORT_TFD       0x20
#define PORT_SIG       0x24
#define PORT_SSTS      0x28
#define PORT_SCTL      0x2C
#define PORT_SERR      0x30
#define PORT_SACT      0x34
#define PORT_CI        0x38
#define PORT_SNTF      0x3C

#define CMD_ST         (1u << 0)
#define CMD_SUD        (1u << 1)
#define CMD_POD        (1u << 2)
#define CMD_CLO        (1u << 3)
#define CMD_FRE        (1u << 4)
#define CMD_FR         (1u << 14)
#define CMD_CR         (1u << 15)

#define IS_DHRS        (1u << 0)
#define IS_PSS         (1u << 1)
#define IS_DSS         (1u << 2)
#define IS_SDBS        (1u << 3)
#define IS_UFS         (1u << 4)
#define IS_PRS         (1u << 5)
#define IS_DPS         (1u << 6)
#define IS_PCS         (1u << 7)
#define IS_DMPS        (1u << 7)
#define IS_PRCS        (1u << 22)
#define IS_IPMS        (1u << 23)
#define IS_OFS         (1u << 24)
#define IS_INFS        (1u << 26)
#define IS_IFS         (1u << 27)
#define IS_HBDS        (1u << 28)
#define IS_HBFS        (1u << 29)
#define IS_TFES        (1u << 30)
#define IS_CPDS        (1u << 31)

#define TFD_ERR        (1u << 0)
#define TFD_DRQ        (1u << 3)
#define TFD_BSY        (1u << 7)

#define SSTS_DET_MASK   0x0F
#define SSTS_DET_PRESENT 0x03
#define SSTS_IPM_MASK   0xF00
#define SSTS_IPM_ACTIVE 0x100

// ======================= FIS types =======================
#define FIS_TYPE_REG_H2D   0x27

// ======================= ATA команды =======================
#define ATA_CMD_READ_DMA_EX  0x25
#define ATA_CMD_WRITE_DMA_EX 0x35
#define ATA_CMD_IDENTIFY     0xEC
#define ATA_CMD_FLUSH_CACHE  0xE7

// ======================= Внутренние структуры =======================
#define AHCI_NUM_SLOTS 32
#define AHCI_CMD_TABLE_SIZE 256
#define AHCI_PRDT_MAX 8

typedef struct {
    u8  used;
    u8  port_num;
    u64 cmd_list_phys;
    u64 fis_phys;
    u64 cmd_table_phys[AHCI_NUM_SLOTS];
    ahci_cmd_header_t* cmd_list;
    u8*                fis;
    ahci_cmd_table_t*  cmd_tables[AHCI_NUM_SLOTS];
    int current_slot;
} ahci_port_t;

// ======================= Глобальное состояние =======================
static volatile u32* g_abar = 0;
static u64 g_abar_phys = 0;
static u8  g_irq = 0;
static u32 g_ports_implemented = 0;
static u32 g_num_ports = 0;

static ahci_port_t g_ports[32];
static ahci_disk_t g_disks[AHCI_MAX_DISKS];
static int         g_disk_count = 0;

// DMA-пул
#define AHCI_DMA_POOL_SIZE (8 * 1024 * 1024)
static u8  g_dma_pool[AHCI_DMA_POOL_SIZE] __attribute__((aligned(4096)));
static u64 g_dma_pool_phys = 0;
static u64 g_dma_pool_used = 0;

static void* dma_alloc(u64 size, u64 align) {
    u64 addr = g_dma_pool_phys + g_dma_pool_used;
    u64 aligned = (addr + align - 1) & ~(align - 1);
    u64 offset = aligned - g_dma_pool_phys;
    if (offset + size > AHCI_DMA_POOL_SIZE) {
        uart_write_string("[ahci] dma pool exhausted\n");
        return 0;
    }
    g_dma_pool_used = offset + size;
    return (void*)(uptr)(g_dma_pool + offset);
}

// ======================= MMIO helpers =======================
static inline u32 abar_read(u32 off) {
    return g_abar[off / 4];
}
static inline void abar_write(u32 off, u32 val) {
    g_abar[off / 4] = val;
}
static inline u32 port_read(int p, u32 off) {
    return g_abar[(0x100 + p * 0x80 + off) / 4];
}
static inline void port_write(int p, u32 off, u32 val) {
    g_abar[(0x100 + p * 0x80 + off) / 4] = val;
}

// ======================= Ожидания =======================
static int port_wait_ready(int p, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 10000;
    while (loops--) {
        u32 tfd = port_read(p, PORT_TFD);
        if (!(tfd & (TFD_BSY | TFD_DRQ))) return AHCI_OK;
        __asm__ volatile ("pause");
    }
    uart_write_string("[ahci] port ");
    uart_write_dec(p);
    uart_write_string(": TFD not ready: 0x");
    uart_write_hex(port_read(p, PORT_TFD));
    uart_write_string("\n");
    return AHCI_ERR_TIMEOUT;
}

static int port_wait_cr_clear(int p, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 10000;
    while (loops--) {
        if (!(port_read(p, PORT_CMD) & CMD_CR)) return AHCI_OK;
        __asm__ volatile ("pause");
    }
    return AHCI_ERR_TIMEOUT;
}

static int port_wait_fr_clear(int p, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 10000;
    while (loops--) {
        if (!(port_read(p, PORT_CMD) & CMD_FR)) return AHCI_OK;
        __asm__ volatile ("pause");
    }
    return AHCI_ERR_TIMEOUT;
}

static int port_wait_cr_fr_set(int p, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 10000;
    while (loops--) {
        u32 c = port_read(p, PORT_CMD);
        if ((c & CMD_CR) && (c & CMD_FR)) return AHCI_OK;
        __asm__ volatile ("pause");
    }
    uart_write_string("[ahci] port ");
    uart_write_dec(p);
    uart_write_string(": CR/FR not set: CMD=0x");
    uart_write_hex(port_read(p, PORT_CMD));
    uart_write_string("\n");
    return AHCI_ERR_TIMEOUT;
}

// ======================= HBA Reset =======================
static int hba_reset(void) {
    u32 ghc = abar_read(HBA_GHC);
    if (ghc & GHC_AE) {
        // UEFI уже поднял AHCI и раскрутил диски — просто сбрасываем глобальные прерывания
        abar_write(HBA_GHC, (ghc & ~GHC_IE) | GHC_AE);
        abar_write(HBA_IS, 0xFFFFFFFF);
        return AHCI_OK;
    }

    abar_write(HBA_GHC, ghc | GHC_AE);
    abar_write(HBA_GHC, abar_read(HBA_GHC) | GHC_HR);

    u64 loops = 5000000;
    while (loops--) {
        if (!(abar_read(HBA_GHC) & GHC_HR)) {
            abar_write(HBA_GHC, abar_read(HBA_GHC) | GHC_AE);
            return AHCI_OK;
        }
        __asm__ volatile ("pause");
    }
    return AHCI_ERR_TIMEOUT;
}

// ======================= Инициализация порта =======================
static int port_init(int p) {
    ahci_port_t* port = &g_ports[p];
    port->port_num = (u8)p;

    // Останавливаем порт
    u32 cmd = port_read(p, PORT_CMD);
    cmd &= ~CMD_ST;
    port_write(p, PORT_CMD, cmd);
    if (port_wait_cr_clear(p, 500) != AHCI_OK) {
        uart_write_string("[ahci] port ");
        uart_write_dec(p);
        uart_write_string(": CR did not clear\n");
        return AHCI_ERR_TIMEOUT;
    }

    cmd = port_read(p, PORT_CMD);
    cmd &= ~CMD_FRE;
    port_write(p, PORT_CMD, cmd);
    if (port_wait_fr_clear(p, 500) != AHCI_OK) {
        uart_write_string("[ahci] port ");
        uart_write_dec(p);
        uart_write_string(": FR did not clear\n");
        return AHCI_ERR_TIMEOUT;
    }

    // Command List (1KB, align 1024)
    void* cl = dma_alloc(1024, 1024);
    if (!cl) return AHCI_ERR_GENERIC;
    port->cmd_list = (ahci_cmd_header_t*)cl;
    port->cmd_list_phys = g_dma_pool_phys + ((u8*)cl - g_dma_pool);
    for (int i = 0; i < 1024 / 4; i++) ((u32*)cl)[i] = 0;

    // FIS (256B, align 256)
    void* fis = dma_alloc(256, 256);
    if (!fis) return AHCI_ERR_GENERIC;
    port->fis = (u8*)fis;
    port->fis_phys = g_dma_pool_phys + ((u8*)fis - g_dma_pool);
    for (int i = 0; i < 256; i++) port->fis[i] = 0;

    // Command Tables
    for (int s = 0; s < AHCI_NUM_SLOTS; s++) {
        void* ct = dma_alloc(AHCI_CMD_TABLE_SIZE, 128);
        if (!ct) return AHCI_ERR_GENERIC;
        port->cmd_tables[s] = (ahci_cmd_table_t*)ct;
        port->cmd_table_phys[s] = g_dma_pool_phys + ((u8*)ct - g_dma_pool);
        for (int i = 0; i < AHCI_CMD_TABLE_SIZE; i++) ((u8*)ct)[i] = 0;

        port->cmd_list[s].cfl   = 0;
        port->cmd_list[s].prdtl = 0;
        port->cmd_list[s].prdbc = 0;
        port->cmd_list[s].ctba  = (u32)(port->cmd_table_phys[s] & 0xFFFFFFFF);
        port->cmd_list[s].ctbau = (u32)(port->cmd_table_phys[s] >> 32);
    }

    port->current_slot = 0;

    // Прописываем адреса
    port_write(p, PORT_CLB,  (u32)(port->cmd_list_phys & 0xFFFFFFFF));
    port_write(p, PORT_CLBU, (u32)(port->cmd_list_phys >> 32));
    port_write(p, PORT_FB,   (u32)(port->fis_phys & 0xFFFFFFFF));
    port_write(p, PORT_FBU,  (u32)(port->fis_phys >> 32));

    // Очищаем статусы
    port_write(p, PORT_IS, 0xFFFFFFFF);
    port_write(p, PORT_SERR, 0xFFFFFFFF);

    // Не включаем прерывания порта — работаем в polling-режиме
    port_write(p, PORT_IE, 0);

    // Запускаем FIS receive и command list
    cmd = port_read(p, PORT_CMD);
    cmd |= CMD_FRE | CMD_ST | CMD_SUD | CMD_POD;
    port_write(p, PORT_CMD, cmd);

    // Ожидаем, пока CR и FR установятся
    if (port_wait_cr_fr_set(p, 500) != AHCI_OK) {
        uart_write_string("[ahci] port ");
        uart_write_dec(p);
        uart_write_string(": failed to start (CR/FR)\n");
        port->used = 0;
        return AHCI_ERR_TIMEOUT;
    }

    port->used = 1;

    // Сигнатура и статус
    u32 sig = port_read(p, PORT_SIG);
    u32 ssts = port_read(p, PORT_SSTS);
    u8  det = ssts & SSTS_DET_MASK;
    u8  ipm = (ssts & SSTS_IPM_MASK) >> 8;

    uart_write_string("[ahci] port ");
    uart_write_dec(p);
    uart_write_string(": sig=0x");
    uart_write_hex(sig);
    uart_write_string(" ssts=0x");
    uart_write_hex(ssts);
    uart_write_string(" DET=");
    uart_write_dec(det);
    uart_write_string(" IPM=");
    uart_write_dec(ipm);
    uart_write_string(" CMD=0x");
    uart_write_hex(port_read(p, PORT_CMD));
    uart_write_string("\n");

    if (det != SSTS_DET_PRESENT) {
        port->used = 0;
        return AHCI_ERR_NODEV;
    }

    return AHCI_OK;
}

// ======================= Поиск слота =======================
static int port_find_slot(int p) {
    u32 ci = port_read(p, PORT_CI);
    for (int s = 0; s < AHCI_NUM_SLOTS; s++) {
        if (!(ci & (1u << s))) return s;
    }
    return -1;
}

// ======================= Ожидание завершения =======================
static int port_wait_completion(int p, int slot, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 10000;
    u64 initial = loops;
    int printed = 0;
    while (loops--) {
        u32 ci = port_read(p, PORT_CI);
        if (!(ci & (1u << slot))) {
            u32 is = port_read(p, PORT_IS);
            u32 tfd = port_read(p, PORT_TFD);
            if (is & IS_TFES) {
                uart_write_string("[ahci] port ");
                uart_write_dec(p);
                uart_write_string(": TFES, IS=0x");
                uart_write_hex(is);
                uart_write_string(" TFD=0x");
                uart_write_hex(tfd);
                uart_write_string(" SERR=0x");
                uart_write_hex(port_read(p, PORT_SERR));
                uart_write_string("\n");
                port_write(p, PORT_IS, is);
                port_write(p, PORT_SERR, 0xFFFFFFFF);
                return AHCI_ERR_IO;
            }
            if (tfd & TFD_ERR) {
                uart_write_string("[ahci] port ");
                uart_write_dec(p);
                uart_write_string(": TFD.ERR, TFD=0x");
                uart_write_hex(tfd);
                uart_write_string(" IS=0x");
                uart_write_hex(is);
                uart_write_string("\n");
                port_write(p, PORT_IS, is);
                port_write(p, PORT_SERR, 0xFFFFFFFF);
                return AHCI_ERR_IO;
            }
            return AHCI_OK;
        }
        // Периодическая диагностика
        if (!printed && (initial - loops) > 1000000) {
            printed = 1;
            uart_write_string("[ahci] port ");
            uart_write_dec(p);
            uart_write_string(": waiting slot=");
            uart_write_dec(slot);
            uart_write_string(" CI=0x");
            uart_write_hex(ci);
            uart_write_string(" TFD=0x");
            uart_write_hex(port_read(p, PORT_TFD));
            uart_write_string(" CMD=0x");
            uart_write_hex(port_read(p, PORT_CMD));
            uart_write_string("\n");
        }
        __asm__ volatile ("pause");
    }
    uart_write_string("[ahci] port ");
    uart_write_dec(p);
    uart_write_string(": TIMEOUT slot=");
    uart_write_dec(slot);
    uart_write_string(" CI=0x");
    uart_write_hex(port_read(p, PORT_CI));
    uart_write_string(" TFD=0x");
    uart_write_hex(port_read(p, PORT_TFD));
    uart_write_string(" IS=0x");
    uart_write_hex(port_read(p, PORT_IS));
    uart_write_string(" CMD=0x");
    uart_write_hex(port_read(p, PORT_CMD));
    uart_write_string("\n");
    return AHCI_ERR_TIMEOUT;
}

// ======================= Исправленная отправка команды (Железный фикс) =======================
static int ahci_issue_cmd(int p, int slot, u8* fis_buf, u64 data_phys,
                          u32 data_bytes, int is_write)
{
    ahci_port_t* port = &g_ports[p];
    ahci_cmd_table_t* ct = port->cmd_tables[slot];

    // 1. ГАРАНТИРОВАННЫЙ АППАРАТНЫЙ ЗАПУСК ДВИЖКА ПОРТА перед отправкой
    u32 cmd_reg = port_read(p, PORT_CMD);
    
    // Если порт или прием FIS физически выключены, или упали биты работы (CR/FR),
    // мы обязаны принудительно перезапустить движок, иначе железо уйдет в TIMEOUT.
    if (!(cmd_reg & CMD_ST) || !(cmd_reg & CMD_FRE) || !(cmd_reg & CMD_CR) || !(cmd_reg & CMD_FR)) {
        uart_write_string("[ahci debug] Движок порта остановлен (CMD=");
        uart_write_hex(cmd_reg);
        uart_write_string("). Перезапуск...\n");

        // Выключаем движки для сброса состояния
        cmd_reg &= ~(CMD_ST | CMD_FRE);
        port_write(p, PORT_CMD, cmd_reg);
        port_wait_cr_clear(p, 500);
        port_wait_fr_clear(p, 500);

        // Включаем заново все необходимые флаги старта
        cmd_reg |= CMD_FRE | CMD_ST | CMD_SUD | CMD_POD;
        port_write(p, PORT_CMD, cmd_reg);

        // Ждем, пока реальный чипсет взведет флаги выполнения (CR и FR)
        if (port_wait_cr_fr_set(p, 500) != AHCI_OK) {
            uart_write_string("[ahci debug] КРИТИЧЕСКАЯ ОШИБКА: Железо отказалось запустить CR/FR движок!\n");
            return AHCI_ERR_GENERIC;
        }
    }

    // Ждём готовности устройства (освобождения BSY и DRQ)
    if (port_wait_ready(p, 5000) != AHCI_OK) return AHCI_ERR_TIMEOUT;

    // Проверяем TFD перед запуском на ошибки
    u32 tfd = port_read(p, PORT_TFD);
    if (tfd & TFD_ERR) {
        uart_write_string("[ahci] issue: TFD.ERR before cmd: 0x");
        uart_write_hex(tfd);
        uart_write_string("\n");
        port_write(p, PORT_IS, port_read(p, PORT_IS));
        port_write(p, PORT_SERR, 0xFFFFFFFF);
        return AHCI_ERR_IO;
    }

    // Копируем FIS (64 байта)
    for (int i = 0; i < 64; i++) ct->cfis[i] = fis_buf[i];

    // Настройка PRDT (Дескриптор физических регионов памяти)
    if (data_bytes > 0) {
        ct->prdt[0].dba  = (u32)(data_phys & 0xFFFFFFFF);
        ct->prdt[0].dbau = (u32)(data_phys >> 32);
        ct->prdt[0].dbc  = (data_bytes - 1) & 0x3FFFFF;  /* bits 21:0 */
        ct->prdt[0].reserved = 0;
    } else {
        ct->prdt[0].dba  = 0;
        ct->prdt[0].dbau = 0;
        ct->prdt[0].dbc  = 0;
        ct->prdt[0].reserved = 0;
    }

    // Настройка заголовка команды (Command Header)
    // Очищаем старые флаги и пишем длину FIS (5 DWORD)
    port->cmd_list[slot].cfl   = 5; 
    port->cmd_list[slot].prdtl = (data_bytes > 0) ? 1 : 0;
    port->cmd_list[slot].prdbc = 0;

    // ВАЖНО: Если это операция записи, мы ОБЯЗАНЫ выставить бит направления W!
    // По спецификации AHCI бит 'W' (Write) — это 6-й бит (0x40) первого DWORD заголовка команды.
    if (is_write) {
        port->cmd_list[slot].cfl |= (1u << 6); // Взводим бит записи
    }

    // Очищаем прерывания и ошибки порта перед отправкой
    port_write(p, PORT_IS, 0xFFFFFFFF);
    port_write(p, PORT_SERR, 0xFFFFFFFF);

    // ЗАПУСК: Пишем бит слота в регистр портов Command Issued
    port_write(p, PORT_CI, 1u << slot);

    // Ждём физического завершения операции контроллером
    return port_wait_completion(p, slot, 5000);
}

// ======================= IDENTIFY =======================
static int ahci_identify(int p, u16* out_data) {
    int slot = port_find_slot(p);
    if (slot < 0) return AHCI_ERR_GENERIC;

    void* buf = dma_alloc(512, 512);
    if (!buf) return AHCI_ERR_GENERIC;
    u64 buf_phys = g_dma_pool_phys + ((u8*)buf - g_dma_pool);
    for (int i = 0; i < 512; i++) ((u8*)buf)[i] = 0;

    fis_h2d_t fis;
    for (int i = 0; i < (int)sizeof(fis); i++) ((u8*)&fis)[i] = 0;
    fis.fis_type = FIS_TYPE_REG_H2D;
    fis.c        = 1;
    fis.pmport   = 0;
    fis.command  = ATA_CMD_IDENTIFY;
    fis.device   = 0;

    int rc = ahci_issue_cmd(p, slot, (u8*)&fis, buf_phys, 512, 0);
    if (rc == AHCI_OK) {
        u16* src = (u16*)buf;
        for (int i = 0; i < 256; i++) out_data[i] = src[i];
    }
    return rc;
}

// ======================= Разбор IDENTIFY =======================
static void parse_identify(ahci_disk_t* disk, const u16* id) {
    // Model: words 27..46
    for (int i = 0; i < 20; i++) {
        u16 w = id[27 + i];
        disk->model[i * 2]     = (u8)(w >> 8);
        disk->model[i * 2 + 1] = (u8)(w & 0xFF);
    }
    disk->model[40] = 0;
    for (int i = 39; i >= 0 && disk->model[i] == ' '; i--) disk->model[i] = 0;

    // Serial: words 10..19
    for (int i = 0; i < 10; i++) {
        u16 w = id[10 + i];
        disk->serial[i * 2]     = (u8)(w >> 8);
        disk->serial[i * 2 + 1] = (u8)(w & 0xFF);
    }
    disk->serial[20] = 0;
    for (int i = 19; i >= 0 && disk->serial[i] == ' '; i--) disk->serial[i] = 0;

    // Firmware: words 23..26
    for (int i = 0; i < 4; i++) {
        u16 w = id[23 + i];
        disk->firmware[i * 2]     = (u8)(w >> 8);
        disk->firmware[i * 2 + 1] = (u8)(w & 0xFF);
    }
    disk->firmware[8] = 0;
    for (int i = 7; i >= 0 && disk->firmware[i] == ' '; i--) disk->firmware[i] = 0;

    // LBA48 (words 100..103)
    u64 lba48 = 0;
    lba48 |= (u64)id[100];
    lba48 |= (u64)id[101] << 16;
    lba48 |= (u64)id[102] << 32;
    lba48 |= (u64)id[103] << 48;

    if (lba48 > 0) {
        disk->sectors = lba48;
    } else {
        disk->sectors = (u64)id[60] | ((u64)id[61] << 16);
    }
    disk->sector_size = 512;
}

// ======================= Чтение секторов =======================
int ahci_read(ahci_disk_t* disk, u64 lba, u32 count, void* buf) {
    if (!disk || !disk->present || !disk->data_buf_virt) return AHCI_ERR_NODEV;
    if (count == 0) return AHCI_OK;

    int p = disk->port;
    u8* dst = (u8*)buf;

    while (count > 0) {
        u32 chunk = (count > 128) ? 128 : count; // 128 секторов = 64 КБ
        u32 bytes = chunk * 512;

        int slot = port_find_slot(p);
        if (slot < 0) return AHCI_ERR_GENERIC;

        fis_h2d_t fis;
        for (int i = 0; i < (int)sizeof(fis); i++) ((u8*)&fis)[i] = 0;
        fis.fis_type = FIS_TYPE_REG_H2D;
        fis.c        = 1;
        fis.command  = ATA_CMD_READ_DMA_EX;
        fis.lba0     = (u8)(lba & 0xFF);
        fis.lba1     = (u8)((lba >> 8) & 0xFF);
        fis.lba2     = (u8)((lba >> 16) & 0xFF);
        fis.lba3     = (u8)((lba >> 24) & 0xFF);
        fis.lba4     = (u8)((lba >> 32) & 0xFF);
        fis.lba5     = (u8)((lba >> 40) & 0xFF);
        fis.device   = 0x40;
        fis.countl   = (u8)(chunk & 0xFF);
        fis.counth   = (u8)((chunk >> 8) & 0xFF);

        int rc = ahci_issue_cmd(p, slot, (u8*)&fis, disk->data_buf_phys, bytes, 0);
        __asm__ volatile ("" ::: "memory");
        if (rc != AHCI_OK) return rc;

        const u8* src = (const u8*)disk->data_buf_virt;
        for (u32 i = 0; i < bytes; i++) dst[i] = src[i];

        lba   += chunk;
        count -= chunk;
        dst   += bytes;
    }
    return AHCI_OK;
}

// ======================= Запись секторов (Исправленная версия) =======================
int ahci_write(ahci_disk_t* disk, u64 lba, u32 count, const void* buf) {
    if (!disk || !disk->present) return AHCI_ERR_NODEV;
    if (count == 0) return AHCI_OK;

    int p = disk->port;

    // Вычисляем объём данных (1 сектор = 512 байт)
    u64 bytes = (u64)count * 512;
    
    // Выделяем выровненный буфер из DMA-пула ядра
    void* dma_buf = dma_alloc(bytes, 4096);
    if (!dma_buf) return AHCI_ERR_GENERIC;
    u64 dma_phys = g_dma_pool_phys + ((u8*)dma_buf - g_dma_pool);

    // Копируем данные из буфера пользователя в DMA-буфер
    const u8* src = (const u8*)buf;
    u8* dst = (u8*)dma_buf;
    for (u64 i = 0; i < bytes; i++) dst[i] = src[i];

    // Ищем свободный командный слот в порту контроллера
    int slot = port_find_slot(p);
    if (slot < 0) return AHCI_ERR_GENERIC;

    // Сбрасываем и подготавливаем структуру FIS Host-to-Device (H2D)
    fis_h2d_t fis;
    for (int i = 0; i < (int)sizeof(fis); i++) ((u8*)&fis)[i] = 0;
    
    fis.fis_type = FIS_TYPE_REG_H2D;
    fis.c        = 1;                 // 1 = Это команда, а не просто обновление регистров
    fis.command  = ATA_CMD_WRITE_DMA_EX; // Команда записи через LBA48 DMA
    
    // Раскладываем 48-битный адрес сектора LBA по байтам FIS-структуры
    fis.lba0 = (u8)(lba & 0xFF);
    fis.lba1 = (u8)((lba >> 8) & 0xFF);
    fis.lba2 = (u8)((lba >> 16) & 0xFF);
    fis.lba3 = (u8)((lba >> 24) & 0xFF);
    fis.lba4 = (u8)((lba >> 32) & 0xFF);
    fis.lba5 = (u8)((lba >> 40) & 0xFF);
    
    fis.device = 0x40;                // Бит 6 = 1 включает режим адресации LBA
    
    // Задаем количество секторов для записи
    fis.countl = (u8)(count & 0xFF);
    fis.counth = (u8)((count >> 8) & 0xFF);

    __asm__ volatile ("wbinvd" ::: "memory");

    // Отправляем команду контроллеру. Последний флаг '1' жестко указывает, 
    // что это операция ЗАПИСИ (is_write = 1) для выставления бита W в Command Header.
    int rc = ahci_issue_cmd(p, slot, (u8*)&fis, dma_phys, (u32)bytes, 1);

    // ВАЖНО: Никаких мгновенных повторных FLUSH_CACHE в этом же слоте!
    // Железо само сбросит кэш по необходимости, либо мы вызовем ahci_flush отдельно.

    return rc;
}

// ======================= Flush =======================
int ahci_flush(ahci_disk_t* disk) {
    if (!disk || !disk->present) return AHCI_ERR_NODEV;
    int p = disk->port;
    int slot = port_find_slot(p);
    if (slot < 0) return AHCI_ERR_GENERIC;

    fis_h2d_t fis;
    for (int i = 0; i < (int)sizeof(fis); i++) ((u8*)&fis)[i] = 0;
    fis.fis_type = FIS_TYPE_REG_H2D;
    fis.c        = 1;
    fis.command  = ATA_CMD_FLUSH_CACHE;

    return ahci_issue_cmd(p, slot, (u8*)&fis, 0, 0, 0);
}

// ======================= PCI поиск AHCI =======================
typedef struct {
    u8  bus, dev, func;
    u64 abar;
    u8  irq;
    u8  revision;
} ahci_pci_t;

static int pci_find_ahci(ahci_pci_t* out) {
    for (u16 bus = 0; bus < 256; bus++) {
        for (u8 dev = 0; dev < 32; dev++) {
            u32 vendor = pci_read32((u8)bus, dev, 0, 0x00);
            if ((vendor & 0xFFFF) == 0xFFFF) continue;

            u8 header_type = (u8)((pci_read32((u8)bus, dev, 0, 0x0C) >> 16) & 0xFF);
            u8 max_func = (header_type & 0x80) ? 8 : 1;

            for (u8 func = 0; func < max_func; func++) {
                u32 vd = pci_read32((u8)bus, dev, func, 0x00);
                if ((vd & 0xFFFF) == 0xFFFF) continue;

                u32 class_rev = pci_read32((u8)bus, dev, func, 0x08);
                u8 class_code = (u8)((class_rev >> 24) & 0xFF);
                u8 subclass   = (u8)((class_rev >> 16) & 0xFF);
                u8 prog_if    = (u8)((class_rev >> 8) & 0xFF);

                if (class_code == 0x01 && subclass == 0x06 && prog_if == 0x01) {
                    out->bus  = (u8)bus;
                    out->dev  = dev;
                    out->func = func;
                    out->revision = (u8)(class_rev & 0xFF);
                    out->irq = (u8)(pci_read32((u8)bus, dev, func, 0x3C) & 0xFF);

                    u32 bar5 = pci_read32((u8)bus, dev, func, 0x24);
                    if (bar5 & 0x1) {
                        uart_write_string("[ahci] BAR5 is I/O, not MMIO\n");
                        continue;
                    }
                    out->abar = (u64)(bar5 & 0xFFFFFFF0);

                    u32 cmd = pci_read32((u8)bus, dev, func, 0x04);
                    cmd |= (1u << 1) | (1u << 2);
                    pci_write32((u8)bus, dev, func, 0x04, cmd);

                    return AHCI_OK;
                }
            }
        }
    }
    return AHCI_ERR_NODEV;
}

// ======================= Дамп =======================
void ahci_dump(void) {
    uart_write_string("=== AHCI dump ===\n");
    if (!g_abar) {
        uart_write_string("[ahci] not initialized\n");
        return;
    }
    uart_write_string("ABAR phys=0x");
    uart_write_hex(g_abar_phys);
    uart_write_string(" IRQ=");
    uart_write_dec(g_irq);
    uart_write_string("\n");

    uart_write_string("CAP=0x");
    uart_write_hex(abar_read(HBA_CAP));
    uart_write_string(" GHC=0x");
    uart_write_hex(abar_read(HBA_GHC));
    uart_write_string(" IS=0x");
    uart_write_hex(abar_read(HBA_IS));
    uart_write_string(" PI=0x");
    uart_write_hex(abar_read(HBA_PI));
    uart_write_string(" VS=0x");
    uart_write_hex(abar_read(HBA_VS));
    uart_write_string("\n");

    for (int p = 0; p < 32; p++) {
        if (!(g_ports_implemented & (1u << p))) continue;
        uart_write_string("  port ");
        uart_write_dec(p);
        uart_write_string(": CMD=0x");
        uart_write_hex(port_read(p, PORT_CMD));
        uart_write_string(" TFD=0x");
        uart_write_hex(port_read(p, PORT_TFD));
        uart_write_string(" SIG=0x");
        uart_write_hex(port_read(p, PORT_SIG));
        uart_write_string(" SSTS=0x");
        uart_write_hex(port_read(p, PORT_SSTS));
        uart_write_string(" CI=0x");
        uart_write_hex(port_read(p, PORT_CI));
        uart_write_string("\n");
    }

    uart_write_string("Disks: ");
    uart_write_dec(g_disk_count);
    uart_write_string("\n");
    for (int i = 0; i < g_disk_count; i++) {
        uart_write_string("  [");
        uart_write_dec(i);
        uart_write_string("] port=");
        uart_write_dec(g_disks[i].port);
        uart_write_string(" model=");
        uart_write_string((const char*)g_disks[i].model);
        uart_write_string(" serial=");
        uart_write_string((const char*)g_disks[i].serial);
        uart_write_string(" sectors=");
        uart_write_dec(g_disks[i].sectors);
        uart_write_string("\n");
    }
    uart_write_string("=== end AHCI ===\n");
}

// ======================= Публичный API =======================
int ahci_get_disk_count(void) { return g_disk_count; }

ahci_disk_t* ahci_get_disk(int index) {
    if (index < 0 || index >= g_disk_count) return 0;
    return &g_disks[index];
}

// ======================= Инициализация =======================
int ahci_init(void) {
    ahci_pci_t pci;
    if (pci_find_ahci(&pci) != AHCI_OK) {
        uart_write_string("[ahci] controller not found\n");
        return AHCI_ERR_NODEV;
    }

    g_abar_phys = pci.abar;
    g_irq = pci.irq;
    paging_map_4k(pci.abar, pci.abar, PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
    g_abar = (volatile u32*)(uptr)pci.abar;

    g_dma_pool_phys = (u64)(uptr)g_dma_pool;
    g_dma_pool_used = 0;

    if (hba_reset() != AHCI_OK) return AHCI_ERR_TIMEOUT;

    g_ports_implemented = abar_read(HBA_PI);
    g_num_ports = 0;
    g_disk_count = 0;

    for (int p = 0; p < 32; p++) {
        if (!(g_ports_implemented & (1u << p))) continue;
        g_num_ports++;

        // 1. Мгновенный отсев пустых портов без задержек и выделения DMA
        u32 ssts = port_read(p, PORT_SSTS);
        if ((ssts & SSTS_DET_MASK) != SSTS_DET_PRESENT) continue;

        // 2. Отсекаем дисковод (0xEB140101) и любые не-HDD устройства ДО port_init() и ahci_identify()
        u32 sig = port_read(p, PORT_SIG);
        if (sig != 0x00000101) {
            uart_write_string("[ahci] port ");
            uart_write_dec(p);
            uart_write_string(": skipped non-HDD device sig=0x");
            uart_write_hex(sig);
            uart_write_string("\n");
            continue;
        }

        if (port_init(p) != AHCI_OK) continue;

        u16 id;
        if (ahci_identify(p, id) != AHCI_OK) continue;

        ahci_disk_t* d = &g_disks[g_disk_count];
        for (int i = 0; i < (int)sizeof(ahci_disk_t); i++) ((u8*)d)[i] = 0;
        d->present   = 1;
        d->port      = (u8)p;
        d->signature = (u16)sig;
        d->atapi     = 0;
        parse_identify(d, id);

        // Выделяем постоянный 64-КБ DMA-буфер для диска (чтобы не тратить пул в ahci_read/write)
        void* io_buf = dma_alloc(65536, 4096);
        if (!io_buf) break;
        d->data_buf_virt = io_buf;
        d->data_buf_phys = g_dma_pool_phys + ((u8*)io_buf - g_dma_pool);

        uart_write_string("[ahci] disk ");
        uart_write_dec(g_disk_count);
        uart_write_string(": \"");
        uart_write_string((const char*)d->model);
        uart_write_string("\" (");
        uart_write_dec(d->sectors / 2048);
        uart_write_string(" MB)\n");

        g_disk_count++;
        if (g_disk_count >= AHCI_MAX_DISKS) break;
    }

    return AHCI_OK;
}