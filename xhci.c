// xhci.c — Минимальный xHCI (USB 3.x) драйвер для AeOS
// Polling-режим + опциональные прерывания (MSI-X / MSI, вектор 0x40)
#include "xhci.h"
#include "paging.h"
#include "uart.h"

/* ======================= Порты ввода-вывода и PCI ======================= */
static inline void outl(u16 port, u32 val) {
    __asm__ volatile ("outl %0, %1" : : "a"(val), "Nd"(port));
}
static inline u32 inl(u16 port) {
    u32 ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "Nd"(port));
    return ret;
}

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

static u16 pci_read16(u8 bus, u8 dev, u8 func, u8 off) {
    u32 v = pci_read32(bus, dev, func, off);
    return (u16)((v >> ((off & 2) * 8)) & 0xFFFF);
}
static void pci_write16(u8 bus, u8 dev, u8 func, u8 off, u16 val) {
    u32 old = pci_read32(bus, dev, func, off);
    u32 shift = (off & 2) * 8;
    u32 mask  = 0xFFFFu << shift;
    u32 nv = (old & ~mask) | ((u32)val << shift);
    pci_write32(bus, dev, func, off, nv);
}

static u8 pci_read8(u8 bus, u8 dev, u8 func, u8 off) {
    u32 v = pci_read32(bus, dev, func, off);
    return (u8)((v >> ((off & 3) * 8)) & 0xFF);
}

/* ======================= Константы xHCI ======================= */

#define XHCI_CAP_CAPLENGTH  0x00
#define XHCI_CAP_HCSPARAMS1 0x04
#define XHCI_CAP_HCSPARAMS2 0x08
#define XHCI_CAP_HCCPARAMS1 0x10
#define XHCI_CAP_DBOFF      0x14
#define XHCI_CAP_RTSOFF     0x18

#define XHCI_OP_USBCMD      0x00
#define XHCI_OP_USBSTS      0x04
#define XHCI_OP_PAGESIZE    0x08
#define XHCI_OP_DNCTRL      0x14
#define XHCI_OP_CRCR        0x18
#define XHCI_OP_DCBAAP      0x30
#define XHCI_OP_CONFIG      0x38

#define USBCMD_RS           (1u << 0)
#define USBCMD_HCRST        (1u << 1)
#define USBCMD_INTE         (1u << 2)
#define USBSTS_HCH          (1u << 0)
#define USBSTS_EINT         (1u << 3)
#define USBSTS_CNR          (1u << 11)

#define XHCI_PORT_PORTSC    0x00
#define PORTSC_CCS          (1u << 0)
#define PORTSC_PED          (1u << 1)
#define PORTSC_PR           (1u << 4)
#define PORTSC_PP           (1u << 9)
#define PORTSC_SPEED_MASK   (0xFu << 10)
#define PORTSC_CSC          (1u << 17)
#define PORTSC_PRC          (1u << 21)

#define XHCI_RT_IMAN        0x20
#define XHCI_RT_IMOD        0x24
#define XHCI_RT_ERSTSZ      0x28
#define XHCI_RT_ERSTBA      0x30
#define XHCI_RT_ERDP        0x38

#define IMAN_IP             (1u << 0)
#define IMAN_IE             (1u << 1)

#define XHCI_IRQ_VECTOR     0x40u
#define IMOD_DEFAULT        4000u

#define TRB_TYPE_NORMAL         1
#define TRB_TYPE_SETUP_STAGE    2
#define TRB_TYPE_DATA_STAGE     3
#define TRB_TYPE_STATUS_STAGE   4
#define TRB_TYPE_LINK           6
#define TRB_TYPE_ENABLE_SLOT    9
#define TRB_TYPE_DISABLE_SLOT   10
#define TRB_TYPE_ADDRESS_DEV    11
#define TRB_TYPE_CONFIG_EP      12
#define TRB_TYPE_EVAL_CTX       13
#define TRB_TYPE_TRANSFER_EVT   32
#define TRB_TYPE_CMD_COMPLETION 33
#define TRB_TYPE_PORT_STATUS_EVT 34

#define TRB_COMP_SUCCESS        1
#define TRB_COMP_SHORT_PACKET   13

typedef struct {
    u64 ring_seg_base;
    u32 ring_seg_size;
    u32 reserved;
} __attribute__((packed)) xhci_erst_entry_t;

typedef struct {
    u32 info1;
    u32 info2;
    u32 tt_info;
    u32 state;
    u32 reserved[4];
} __attribute__((packed)) xhci_slot_ctx_t;

typedef struct {
    u32 ep_info1;
    u32 ep_info2;
    u64 tr_dequeue_ptr;
    u32 tx_info;
    u32 reserved[3];
} __attribute__((packed)) xhci_ep_ctx_t;

typedef struct {
    u8  bLength;
    u8  bDescriptorType;
    u16 bcdUSB;
    u8  bDeviceClass;
    u8  bDeviceSubClass;
    u8  bDeviceProtocol;
    u8  bMaxPacketSize0;
    u16 idVendor;
    u16 idProduct;
    u16 bcdDevice;
    u8  iManufacturer;
    u8  iProduct;
    u8  iSerialNumber;
    u8  bNumConfigurations;
} __attribute__((packed)) usb_device_desc_t;

/* ======================= DMA-пул ======================= */
#define XHCI_DMA_POOL_SIZE (4 * 1024 * 1024)
// Вместо static u8 g_dma_pool[XHCI_DMA_POOL_SIZE]:
static u8* g_dma_pool = 0;
static u64 g_dma_pool_phys = 0;
static u64 g_dma_pool_used = 0;

static void* dma_alloc(u64 size, u64 align) {
    u64 addr = g_dma_pool_phys + g_dma_pool_used;
    u64 aligned = (addr + align - 1) & ~(align - 1);
    u64 offset = aligned - g_dma_pool_phys;
    if (offset + size > XHCI_DMA_POOL_SIZE) {
        uart_write_string("[xhci] DMA pool exhausted\n");
        return 0;
    }
    g_dma_pool_used = offset + size;
    u8* ptr = g_dma_pool + offset;
    for (u64 i = 0; i < size; i++) ptr[i] = 0;
    return (void*)ptr;
}

static inline u64 dma_virt_to_phys(const void* ptr) {
    return g_dma_pool_phys + ((const u8*)ptr - g_dma_pool);
}

/* ======================= Глобальное состояние ======================= */
#define RING_TRBS 64

static volatile u8* g_mmio = 0;
static volatile u8* g_cap  = 0;
static volatile u8* g_op   = 0;
static volatile u8* g_rt   = 0;
static volatile u32* g_db  = 0;

static u8  g_max_slots = 0;
static u8  g_max_ports = 0;
static u8  g_ctx_size  = 32;

static u64*        g_dcbaa = 0;
static xhci_trb_t* g_cmd_ring = 0;
static u32         g_cmd_enq = 0;
static u8          g_cmd_pcs = 1;

static xhci_trb_t* g_evt_ring = 0;
static u32         g_evt_deq = 0;
static u8          g_evt_ccs = 1;

static xhci_usb_dev_t g_devices[XHCI_MAX_DEVICES];
static int            g_device_count = 0;

static usb_mouse_state_t g_mouse_state = { 400, 300, 1024, 768, 0, 0 };
static int               g_mouse_present = 0;
static int               g_mouse_dirty = 0;
// Рядом с объявлением g_mouse_dirty в xhci.c:
static volatile u8 g_mouse_click_latch = 0;

static volatile int g_port_change_pending = 0;

static u8  g_pending_port  = 0;
static u32 g_pending_ticks = 0;

static volatile int g_xhci_sync_busy = 0;

static u8 g_xhci_bus  = 0;
static u8 g_xhci_dev  = 0;
static u8 g_xhci_func = 0;
static volatile int g_irq_enabled = 0;

/* Отладочные счётчики */
static volatile u32 g_dbg_evt_total   = 0;
static volatile u32 g_dbg_mouse_evt   = 0;
static volatile u32 g_dbg_mouse_armed = 0;

void xhci_mouse_set_bounds(int width, int height) {
    if (width > 0)  g_mouse_state.max_x = width;
    if (height > 0) g_mouse_state.max_y = height;
    if (g_mouse_state.x >= g_mouse_state.max_x) g_mouse_state.x = g_mouse_state.max_x - 1;
    if (g_mouse_state.y >= g_mouse_state.max_y) g_mouse_state.y = g_mouse_state.max_y - 1;
}

/* ======================= MMIO хелперы ======================= */
static inline u32 mmio_read32(volatile void* base, u32 off) {
    return *(volatile u32*)((volatile u8*)base + off);
}
static inline void mmio_write32(volatile void* base, u32 off, u32 val) {
    *(volatile u32*)((volatile u8*)base + off) = val;
}
static inline void mmio_write64(volatile void* base, u32 off, u64 val) {
    *(volatile u32*)((volatile u8*)base + off)     = (u32)(val & 0xFFFFFFFF);
    *(volatile u32*)((volatile u8*)base + off + 4) = (u32)(val >> 32);
}

static void delay_loops(u64 count) {
    while (count--) {
        __asm__ volatile ("pause");
    }
}

extern volatile u64 g_pit_ticks;

static void delay_ms(u32 ms) {
    u64 flags;
    __asm__ volatile ("pushfq\n\t" "popq %0\n\t" : "=r"(flags) : : "memory");

    if (flags & (1ULL << 9)) {
        u64 ticks_to_wait = (ms + 9) / 10;
        if (ticks_to_wait == 0) ticks_to_wait = 1;
        u64 target = g_pit_ticks + ticks_to_wait;
        while (g_pit_ticks < target) {
            __asm__ volatile ("hlt");
        }
    } else {
        delay_loops((u64)ms * 100000ULL);
    }
}

/* ======================= Критическая секция ======================= */
static inline u64 irq_save(void) {
    u64 flags;
    __asm__ volatile ("pushfq\n\t" "popq %0\n\t" "cli" : "=r"(flags) : : "memory");
    return flags;
}
static inline void irq_restore(u64 flags) {
    __asm__ volatile ("pushq %0\n\t" "popfq" : : "r"(flags) : "memory", "cc");
}

/* ======================= PCI MSI / MSI-X ======================= */

static u32 pci_read32_xhci(u8 bus, u8 slot, u8 func, u8 offset) {
    u32 lo = pci_read16(bus, slot, func, offset);
    u32 hi = pci_read16(bus, slot, func, (u8)(offset + 2));
    return lo | (hi << 16);
}

static int xhci_setup_msix(u8 bus, u8 slot, u8 func, u8 cap) {
    u16 msg_ctrl = pci_read16(bus, slot, func, (u8)(cap + 2));
    u32 table_info = pci_read32_xhci(bus, slot, func, (u8)(cap + 4));

    u8  bir          = (u8)(table_info & 0x7);
    u32 table_offset = table_info & ~0x7U;

    u8 bar_reg = (u8)(0x10 + bir * 4);
    u32 bar_lo = pci_read32_xhci(bus, slot, func, bar_reg);
    u64 bar_phys = (u64)(bar_lo & ~0xFULL);
    if (((bar_lo >> 1) & 0x3) == 0x2) {
        u32 bar_hi = pci_read32_xhci(bus, slot, func, (u8)(bar_reg + 4));
        bar_phys |= ((u64)bar_hi << 32);
    }
    if (!bar_phys) return 0;

    u64 table_phys = bar_phys + table_offset;
    paging_map_4k(table_phys & ~0xFFFULL, table_phys & ~0xFFFULL,
                  PTE_PRESENT | PTE_WRITABLE | (1ULL << 4));

    volatile u32* msix_entry0 = (volatile u32*)(uptr)table_phys;

    msg_ctrl |= (1U << 15) | (1U << 14);
    pci_write16(bus, slot, func, (u8)(cap + 2), msg_ctrl);

    msix_entry0[0] = 0xFEE00000U;
    msix_entry0[1] = 0x00000000U;
    msix_entry0[2] = XHCI_IRQ_VECTOR;
    msix_entry0[3] = 0x00000000U;

    msg_ctrl &= ~(1U << 14);
    pci_write16(bus, slot, func, (u8)(cap + 2), msg_ctrl);
    return 1;
}

static int xhci_setup_msi(u8 bus, u8 slot, u8 func, u8 cap) {
    u16 msg_ctrl = pci_read16(bus, slot, func, (u8)(cap + 2));
    int is_64 = (msg_ctrl >> 7) & 1;

    pci_write32(bus, slot, func, (u8)(cap + 4), 0xFEE00000U);
    if (is_64) {
        pci_write32(bus, slot, func, (u8)(cap + 8), 0);
        pci_write16(bus, slot, func, (u8)(cap + 12), XHCI_IRQ_VECTOR);
    } else {
        pci_write16(bus, slot, func, (u8)(cap + 8), XHCI_IRQ_VECTOR);
    }

    msg_ctrl = (u16)((msg_ctrl & ~(0x7U << 4)) | 0x0001U);
    pci_write16(bus, slot, func, (u8)(cap + 2), msg_ctrl);
    return 1;
}

static void xhci_enable_interrupts(u8 bus, u8 slot, u8 func) {
    u16 status = pci_read16(bus, slot, func, 0x06);
    if (!(status & (1 << 4))) {
        uart_write_string("[xhci] PCI capabilities list not supported\n");
        return;
    }

    u16 cmd = pci_read16(bus, slot, func, 0x04);
    pci_write16(bus, slot, func, 0x04, (u16)(cmd | (1U << 10)));

    u8 cap = pci_read8(bus, slot, func, 0x34) & 0xFC;
    while (cap) {
        u8 id   = pci_read8(bus, slot, func, cap);
        u8 next = pci_read8(bus, slot, func, (u8)(cap + 1)) & 0xFC;
        if (id == 0x11) {
            if (xhci_setup_msix(bus, slot, func, cap)) {
                uart_write_string("[xhci] MSI-X enabled on vector 0x40\n");
                g_irq_enabled = 1;
                return;
            }
        }
        cap = next;
    }

    cap = pci_read8(bus, slot, func, 0x34) & 0xFC;
    while (cap) {
        u8 id   = pci_read8(bus, slot, func, cap);
        u8 next = pci_read8(bus, slot, func, (u8)(cap + 1)) & 0xFC;
        if (id == 0x05) {
            if (xhci_setup_msi(bus, slot, func, cap)) {
                uart_write_string("[xhci] MSI enabled on vector 0x40\n");
                g_irq_enabled = 1;
                return;
            }
        }
        cap = next;
    }

    uart_write_string("[xhci] Neither MSI-X nor MSI available!\n");
    g_irq_enabled = 0;
}

/* ======================= Захват владения у BIOS ======================= */
static void xhci_take_bios_ownership(u32 hccparams1) {
    u32 xecp = (hccparams1 >> 16) & 0xFFFF;
    if (!xecp) return;

    u32 offset = xecp << 2;
    while (offset) {
        u32 cap = mmio_read32(g_mmio, offset);
        u8 cap_id = (u8)(cap & 0xFF);
        if (cap_id == 1) {
            if (cap & (1u << 16)) {
                mmio_write32(g_mmio, offset, cap | (1u << 24));
                u64 loops = 50000000;
                while (loops--) {
                    u32 v = mmio_read32(g_mmio, offset);
                    if (!(v & (1u << 16)) && (v & (1u << 24))) break;
                    __asm__ volatile ("pause");
                }
                u32 ctl = mmio_read32(g_mmio, offset + 4);
                ctl &= ~((1u << 0) | (1u << 4) | (1u << 13) | (1u << 14) | (1u << 15));
                ctl |= (7u << 29);
                mmio_write32(g_mmio, offset + 4, ctl);
            }
            break;
        }
        u8 next = (u8)((cap >> 8) & 0xFF);
        if (!next) break;
        offset += (u32)next << 2;
    }
}

/* ======================= Кольца TRB ======================= */
static void cmd_ring_enqueue(u64 param, u32 status, u32 control) {
    xhci_trb_t* trb = &g_cmd_ring[g_cmd_enq];
    trb->param   = param;
    trb->status  = status;
    trb->control = (control & ~1u) | (g_cmd_pcs ? 1u : 0u);

    g_cmd_enq++;
    if (g_cmd_enq == RING_TRBS - 1) {
        xhci_trb_t* link = &g_cmd_ring[g_cmd_enq];
        link->param   = dma_virt_to_phys(g_cmd_ring);
        link->status  = 0;
        link->control = (TRB_TYPE_LINK << 10) | (1u << 1) | (g_cmd_pcs ? 1u : 0u);
        g_cmd_enq = 0;
        g_cmd_pcs ^= 1;
    }
}

static void xhci_handle_mouse_event(xhci_trb_t* evt);

/*
 * Единая точка вычитки Event Ring.
 * Должна вызываться ТОЛЬКО с запрещёнными прерываниями (или из IRQ).
 * Возвращает 1, если было обработано событие мыши.
 */
static int xhci_drain_event_ring_locked(int max_events, int wake) {
    if (!g_evt_ring) return 0;

    int got_mouse = 0;
    int guard = max_events > 0 ? max_events : RING_TRBS;

    while (guard--) {
        xhci_trb_t* evt = &g_evt_ring[g_evt_deq];
        u32 ctrl = evt->control;
        u8 cycle = (u8)(ctrl & 1u);
        if (cycle != g_evt_ccs) break;

        u8 type = (u8)((ctrl >> 10) & 0x3F);
        xhci_trb_t local = *evt;

        g_evt_deq++;
        if (g_evt_deq == RING_TRBS) {
            g_evt_deq = 0;
            g_evt_ccs ^= 1;
        }

        u64 erdp = dma_virt_to_phys(&g_evt_ring[g_evt_deq]) | (1ULL << 3);
        mmio_write64(g_rt, XHCI_RT_ERDP, erdp);

        g_dbg_evt_total++;

        if (type == TRB_TYPE_TRANSFER_EVT) {
            xhci_handle_mouse_event(&local);
            got_mouse = 1;
        } else if (type == TRB_TYPE_PORT_STATUS_EVT) {
            g_port_change_pending = 1;
            if (wake) {
                extern void sched_unblock_usb(void);
                sched_unblock_usb();
            }
        }
    }

    if (got_mouse && wake) {
        extern void sched_unblock_input(void);
        sched_unblock_input();
    }
    return got_mouse;
}

/* Публичная версия с защитой от IRQ-race */
static int xhci_drain_event_ring(int max_events, int wake) {
    u64 flags = irq_save();
    int rc = xhci_drain_event_ring_locked(max_events, wake);
    irq_restore(flags);
    return rc;
}

/* Ожидание события с фильтрацией по slot_id и ep_id (для TRANSFER_EVT) */
static int event_ring_wait_ep(u8 expected_type, u8 exp_slot, u8 exp_ep,
                              xhci_trb_t* out_evt, u32 timeout_ms) {
    u64 loops = (u64)timeout_ms * 100000ULL;
    while (loops--) {
        int progressed = 0;

        u64 flags = irq_save();
        if (g_evt_ring) {
            xhci_trb_t* evt = &g_evt_ring[g_evt_deq];
            u32 ctrl = evt->control;
            u8 cycle = (u8)(ctrl & 1u);
            if (cycle == g_evt_ccs) {
                u8 type     = (u8)((ctrl >> 10) & 0x3F);
                u8 evt_slot = (u8)((ctrl >> 24) & 0xFF);
                u8 evt_ep   = (u8)((ctrl >> 16) & 0x1F);
                xhci_trb_t local = *evt;

                g_evt_deq++;
                if (g_evt_deq == RING_TRBS) {
                    g_evt_deq = 0;
                    g_evt_ccs ^= 1;
                }
                u64 erdp = dma_virt_to_phys(&g_evt_ring[g_evt_deq]) | (1ULL << 3);
                mmio_write64(g_rt, XHCI_RT_ERDP, erdp);

                g_dbg_evt_total++;

                int match = (type == expected_type);
                if (match && expected_type == TRB_TYPE_TRANSFER_EVT && exp_slot != 0) {
                    if (evt_slot != exp_slot || evt_ep != exp_ep) {
                        match = 0; // Это событие от другого устройства (например, мыши)!
                    }
                }

                if (match) {
                    if (out_evt) *out_evt = local;
                    irq_restore(flags);
                    return XHCI_OK;
                }
                if (type == TRB_TYPE_TRANSFER_EVT) {
                    xhci_handle_mouse_event(&local);
                } else if (type == TRB_TYPE_PORT_STATUS_EVT) {
                    g_port_change_pending = 1;
                }
                progressed = 1;
            }
        }
        irq_restore(flags);

        if (!progressed) __asm__ volatile ("pause");
    }
    u64 erdp = dma_virt_to_phys(&g_evt_ring[g_evt_deq]) | (1ULL << 3);
    mmio_write64(g_rt, XHCI_RT_ERDP, erdp);
    return XHCI_ERR_TIMEOUT;
}

static int event_ring_wait(u8 expected_type, xhci_trb_t* out_evt, u32 timeout_ms) {
    return event_ring_wait_ep(expected_type, 0, 0, out_evt, timeout_ms);
}


/* ======================= Отладка ======================= */
static void xhci_dump_regs(const char* tag) {
    uart_write_string("[xhci-dbg] ");
    uart_write_string(tag);
    uart_write_string(": USBCMD=0x");
    uart_write_hex(mmio_read32(g_op, XHCI_OP_USBCMD));
    uart_write_string(" USBSTS=0x");
    uart_write_hex(mmio_read32(g_op, XHCI_OP_USBSTS));
    uart_write_string("\n");
}

void xhci_dbg_stats(void) {
    uart_write_string("[xhci-dbg] evt_total=");
    uart_write_dec(g_dbg_evt_total);
    uart_write_string(" mouse_evt=");
    uart_write_dec(g_dbg_mouse_evt);
    uart_write_string(" mouse_armed=");
    uart_write_dec(g_dbg_mouse_armed);
    uart_write_string(" present=");
    uart_write_dec(g_mouse_present);
    uart_write_string("\n");
}

/* ======================= Команды ======================= */
static int xhci_send_command(u64 param, u32 status, u32 control, xhci_trb_t* out_evt) {
    cmd_ring_enqueue(param, status, control);
    __asm__ volatile ("wbinvd" ::: "memory");
    *g_db = 0;

    xhci_trb_t local_evt;
    xhci_trb_t* ev = out_evt ? out_evt : &local_evt;

    int rc = event_ring_wait(TRB_TYPE_CMD_COMPLETION, ev, 100);
    if (rc != XHCI_OK) {
        uart_write_string("[xhci-dbg] CMD TIMEOUT! ctrl=0x");
        uart_write_hex(control);
        uart_write_string("\n");
        xhci_dump_regs("cmd_timeout");
        return rc;
    }

    u8 comp_code = (u8)((ev->status >> 24) & 0xFF);
    if (comp_code != TRB_COMP_SUCCESS) {
        uart_write_string("[xhci-dbg] CMD ERR code=");
        uart_write_dec(comp_code);
        uart_write_string(" ctrl=0x");
        uart_write_hex(control);
        uart_write_string("\n");
        return XHCI_ERR_TRB;
    }
    return XHCI_OK;
}

static int xhci_control_in(u8 slot_id, xhci_trb_t* ep0_ring, u32* ep0_enq, u8* ep0_pcs,
                           u64 setup_packet, void* data_buf, u16 length)
{
    u64 data_phys = dma_virt_to_phys(data_buf);

    xhci_trb_t* t1 = ep0_ring + (*ep0_enq);
    t1->param   = setup_packet;
    t1->status  = 8;
    t1->control = (TRB_TYPE_SETUP_STAGE << 10) | (1u << 6) | (3u << 16) | (*ep0_pcs);
    (*ep0_enq)++;

    xhci_trb_t* t2 = ep0_ring + (*ep0_enq);
    t2->param   = data_phys;
    t2->status  = length;
    t2->control = (TRB_TYPE_DATA_STAGE << 10) | (1u << 16) | (*ep0_pcs);
    (*ep0_enq)++;

    xhci_trb_t* t3 = ep0_ring + (*ep0_enq);
    t3->param   = 0;
    t3->status  = 0;
    t3->control = (TRB_TYPE_STATUS_STAGE << 10) | (1u << 5) | (*ep0_pcs);
    (*ep0_enq)++;

    if (*ep0_enq >= RING_TRBS - 4) {
        xhci_trb_t* link = ep0_ring + (*ep0_enq);
        link->param   = dma_virt_to_phys(ep0_ring);
        link->status  = 0;
        link->control = (TRB_TYPE_LINK << 10) | (1u << 1) | (*ep0_pcs);
        *ep0_enq = 0;
        *ep0_pcs ^= 1;
    }

    __asm__ volatile ("wbinvd" ::: "memory");
    *(g_db + slot_id) = 1;

    xhci_trb_t evt;
    int rc = event_ring_wait(TRB_TYPE_TRANSFER_EVT, &evt, 100);
    if (rc != XHCI_OK) {
        uart_write_string("[xhci-dbg] XFER TIMEOUT slot=");
        uart_write_dec(slot_id);
        uart_write_string("\n");
        return rc;
    }

    __asm__ volatile ("wbinvd" ::: "memory");

    u8 comp = (u8)((evt.status >> 24) & 0xFF);
    if (comp != TRB_COMP_SUCCESS && comp != TRB_COMP_SHORT_PACKET) {
        uart_write_string("[xhci-dbg] XFER ERR code=");
        uart_write_dec(comp);
        uart_write_string(" slot=");
        uart_write_dec(slot_id);
        uart_write_string("\n");
        return XHCI_ERR_TRB;
    }
    return XHCI_OK;
}

/* ======================= Скорость / MPS ======================= */
static u16 default_mps_for_speed(u8 speed) {
    switch (speed) {
        case 1: return 8;
        case 2: return 8;
        case 3: return 64;
        case 4:
        case 5: return 512;
        default: return 8;
    }
}

static void xhci_write_portsc(u32 port_off, u32 bits) {
    u32 sc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);
    sc &= PORTSC_PP;
    mmio_write32(g_op, port_off + XHCI_PORT_PORTSC, sc | bits);
}

static void xhci_intel_phy_host_mode(u32 hcc1) {
    u32 xecp = (hcc1 >> 16) & 0xFFFF;
    if (!xecp) return;

    u32 off = xecp << 2;
    int guard = 32;
    while (off && guard--) {
        u32 cap  = mmio_read32(g_mmio, off);
        u8  id   = (u8)(cap & 0xFF);
        u8  next = (u8)((cap >> 8) & 0xFF);
        if (id == 192) {
            u32 cfg0 = mmio_read32(g_mmio, off + 4);
            cfg0 |= (1u << 21);
            cfg0 &= ~((1u << 20) | (1u << 24));
            mmio_write32(g_mmio, off + 4, cfg0);
            uart_write_string("[xhci] Intel DRD Host Mode set\n");
            break;
        }
        if (!next) break;
        off += (u32)next << 2;
    }
}

/* ======================= USB дескрипторы ======================= */
typedef struct {
    u8  bLength;
    u8  bDescriptorType;
    u16 wTotalLength;
    u8  bNumInterfaces;
    u8  bConfigurationValue;
    u8  iConfiguration;
    u8  bmAttributes;
    u8  bMaxPower;
} __attribute__((packed)) usb_config_desc_t;

typedef struct {
    u8  bLength;
    u8  bDescriptorType;
    u8  bInterfaceNumber;
    u8  bAlternateSetting;
    u8  bNumEndpoints;
    u8  bInterfaceClass;
    u8  bInterfaceSubClass;
    u8  bInterfaceProtocol;
    u8  iInterface;
} __attribute__((packed)) usb_iface_desc_t;

typedef struct {
    u8  bLength;
    u8  bDescriptorType;
    u8  bEndpointAddress;
    u8  bmAttributes;
    u16 wMaxPacketSize;
    u8  bInterval;
} __attribute__((packed)) usb_ep_desc_t;

typedef struct {
    u32 dCBWSignature;
    u32 dCBWTag;
    u32 dCBWDataTransferLength;
    u8  bmCBWFlags;
    u8  bCBWLUN;
    u8  bCBWCBLength;
    u8  CBWCB[16];
} __attribute__((packed)) usb_msc_cbw_t;

typedef struct {
    u32 dCSWSignature;
    u32 dCSWTag;
    u32 dCSWDataResidue;
    u8  bCSWStatus;
} __attribute__((packed)) usb_msc_csw_t;

static int xhci_control_no_data(xhci_usb_dev_t* d, u64 setup_packet) {
    xhci_trb_t* t1 = d->ep0_ring + d->ep0_enq;
    t1->param   = setup_packet;
    t1->status  = 8;
    t1->control = (TRB_TYPE_SETUP_STAGE << 10) | (1u << 6) | (0u << 16) | d->ep0_pcs;
    d->ep0_enq++;

    xhci_trb_t* t2 = d->ep0_ring + d->ep0_enq;
    t2->param   = 0;
    t2->status  = 0;
    t2->control = (TRB_TYPE_STATUS_STAGE << 10) | (1u << 5) | (1u << 16) | d->ep0_pcs;
    d->ep0_enq++;

    if (d->ep0_enq >= XHCI_RING_TRBS - 4) {
        xhci_trb_t* link = d->ep0_ring + d->ep0_enq;
        link->param   = dma_virt_to_phys(d->ep0_ring);
        link->status  = 0;
        link->control = (TRB_TYPE_LINK << 10) | (1u << 1) | d->ep0_pcs;
        d->ep0_enq = 0;
        d->ep0_pcs ^= 1;
    }

    __asm__ volatile ("wbinvd" ::: "memory");
    *(g_db + d->slot_id) = 1;

    xhci_trb_t evt;
    int rc = event_ring_wait(TRB_TYPE_TRANSFER_EVT, &evt, 100);
    if (rc != XHCI_OK) return rc;
    u8 comp = (u8)((evt.status >> 24) & 0xFF);
    return (comp == TRB_COMP_SUCCESS) ? XHCI_OK : XHCI_ERR_TRB;
}

static void xhci_ensure_port_u0(u8 port_num) {
    if (port_num == 0 || port_num > g_max_ports) return;
    u32 port_off = 0x400 + (u32)(port_num - 1) * 0x10;
    u32 sc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);
    u32 pls = (sc >> 5) & 0xFu;
    if (pls == 3) { // U3 Suspend -> переводим в U0
        u32 wake = (sc & PORTSC_PP) | (1u << 16) | (0u << 5); // LWS=1, PLS=0 (U0)
        mmio_write32(g_op, port_off + XHCI_PORT_PORTSC, wake);
        delay_ms(20);
    }
}

static int xhci_bulk_transfer(xhci_usb_dev_t* d, int is_in, void* dma_buf, u32 len) {
    xhci_ensure_port_u0(d->port);

    xhci_trb_t* ring = is_in ? d->bulk_in_ring : d->bulk_out_ring;
    u32* enq         = is_in ? &d->bulk_in_enq : &d->bulk_out_enq;
    u8*  pcs         = is_in ? &d->bulk_in_pcs : &d->bulk_out_pcs;
    u8   dci         = is_in ? d->bulk_in_dci : d->bulk_out_dci;

    xhci_trb_t* trb = ring + (*enq);
    trb->param   = dma_virt_to_phys(dma_buf);
    trb->status  = len;
    trb->control = (TRB_TYPE_NORMAL << 10) | (1u << 5) | (1u << 2) | (*pcs);
    (*enq)++;

    if (*enq >= XHCI_RING_TRBS - 2) {
        xhci_trb_t* link = ring + (*enq);
        link->param   = dma_virt_to_phys(ring);
        link->status  = 0;
        link->control = (TRB_TYPE_LINK << 10) | (1u << 1) | (*pcs);
        *enq = 0;
        *pcs ^= 1;
    }

    g_xhci_sync_busy = 1;
    __asm__ volatile ("mfence" ::: "memory");
    *(g_db + d->slot_id) = dci;

    xhci_trb_t evt;
    int rc = event_ring_wait_ep(TRB_TYPE_TRANSFER_EVT, d->slot_id, dci, &evt, 1000);
    g_xhci_sync_busy = 0;

    if (rc != XHCI_OK) {
        uart_write_string("[xhci-bulk] TIMEOUT is_in=");
        uart_write_dec(is_in);
        uart_write_string(" dci=");
        uart_write_dec(dci);
        uart_write_string(" len=");
        uart_write_dec(len);
        uart_write_string(" portsc=0x");
        uart_write_hex(mmio_read32(g_op, 0x400 + (u32)(d->port - 1) * 0x10));
        uart_write_string("\n");
        return rc;
    }

    u8 comp = (u8)((evt.status >> 24) & 0xFF);
    if (comp != TRB_COMP_SUCCESS && comp != TRB_COMP_SHORT_PACKET) {
        uart_write_string("[xhci-bulk] ERR comp=");
        uart_write_dec(comp);
        uart_write_string(" is_in=");
        uart_write_dec(is_in);
        uart_write_string(" dci=");
        uart_write_dec(dci);
        uart_write_string(" rem=");
        uart_write_dec(evt.status & 0xFFFFFFu);
        uart_write_string("\n");
        return XHCI_ERR_TRB;
    }
    return XHCI_OK;
}

static u32 g_msc_tag = 1;

static int xhci_msc_scsi_cmd(xhci_usb_dev_t* d, const u8* cdb, u8 cdb_len,
                             int data_in, void* data_dma, u32 data_len)
{
    static usb_msc_cbw_t* cbw = 0;
    static usb_msc_csw_t* csw = 0;
    if (!cbw) cbw = (usb_msc_cbw_t*)dma_alloc(64, 64);
    if (!csw) csw = (usb_msc_csw_t*)dma_alloc(64, 64);
    if (!cbw || !csw) return XHCI_ERR_GENERIC;

    for (int i = 0; i < (int)sizeof(usb_msc_cbw_t); i++) ((u8*)cbw)[i] = 0;
    for (int i = 0; i < (int)sizeof(usb_msc_csw_t); i++) ((u8*)csw)[i] = 0;

    u32 tag = g_msc_tag++;
    cbw->dCBWSignature          = 0x43425355u;
    cbw->dCBWTag                = tag;
    cbw->dCBWDataTransferLength = data_len;
    cbw->bmCBWFlags             = data_in ? 0x80 : 0x00;
    cbw->bCBWLUN                = 0;
    cbw->bCBWCBLength           = cdb_len;
    for (u8 i = 0; i < cdb_len && i < 16; i++) cbw->CBWCB[i] = cdb[i];

    if (xhci_bulk_transfer(d, 0, cbw, 31) != XHCI_OK) {
        uart_write_string("[xhci-msc] ERR CBW stage op=0x");
        uart_write_hex(cdb[0]);
        uart_write_string("\n");
        return XHCI_ERR_IO;
    }
    if (data_len > 0 && data_dma) {
        if (xhci_bulk_transfer(d, data_in, data_dma, data_len) != XHCI_OK) {
            uart_write_string("[xhci-msc] ERR DATA stage op=0x");
            uart_write_hex(cdb[0]);
            uart_write_string(" in=");
            uart_write_dec(data_in);
            uart_write_string("\n");
            return XHCI_ERR_IO;
        }
    }
    if (xhci_bulk_transfer(d, 1, csw, 13) != XHCI_OK) {
        uart_write_string("[xhci-msc] ERR CSW recv stage op=0x");
        uart_write_hex(cdb[0]);
        uart_write_string("\n");
        return XHCI_ERR_IO;
    }

    if (csw->dCSWSignature != 0x53425355u || csw->dCSWTag != tag || csw->bCSWStatus != 0) {
        uart_write_string("[xhci-msc] ERR CSW status op=0x");
        uart_write_hex(cdb[0]);
        uart_write_string(" sig=0x");
        uart_write_hex(csw->dCSWSignature);
        uart_write_string(" status=");
        uart_write_dec(csw->bCSWStatus);
        uart_write_string(" residue=");
        uart_write_dec(csw->dCSWDataResidue);
        uart_write_string("\n");
        return XHCI_ERR_IO;
    }
    return XHCI_OK;
}

/* ======================= MSC ======================= */
static int xhci_setup_msc(xhci_usb_dev_t* d) {
    u8* cfg_buf = (u8*)dma_alloc(512, 64);
    if (!cfg_buf) return -1;

    u64 setup_cfg = 0x80ULL | (0x06ULL << 8) | (0x0200ULL << 16) | (255ULL << 48);
    if (xhci_control_in(d->slot_id, d->ep0_ring, &d->ep0_enq, &d->ep0_pcs,
                        setup_cfg, cfg_buf, 255) != XHCI_OK) {
        return -1;
    }

    usb_config_desc_t* cfg = (usb_config_desc_t*)cfg_buf;
    u16 total_len = cfg->wTotalLength;
    if (total_len > 512) total_len = 512;

    int found_msc = 0;
    u16 off = 0;
    while (off + 2 <= total_len) {
        u8 len  = *(cfg_buf + off);
        u8 type = *(cfg_buf + off + 1);
        if (len == 0) break;
        if (type == 4 && len >= sizeof(usb_iface_desc_t)) {
            usb_iface_desc_t* iface = (usb_iface_desc_t*)(cfg_buf + off);
            if (iface->bInterfaceClass == 0x08 &&
                iface->bInterfaceSubClass == 0x06 &&
                iface->bInterfaceProtocol == 0x50) {
                found_msc = 1;
                d->iface_num = iface->bInterfaceNumber;
            } else if (found_msc) {
                break;
            }
        } else if (type == 5 && found_msc && len >= sizeof(usb_ep_desc_t)) {
            usb_ep_desc_t* ep = (usb_ep_desc_t*)(cfg_buf + off);
            if ((ep->bmAttributes & 0x03) == 2) {
                u8 ep_num = ep->bEndpointAddress & 0x0F;
                if (ep->bEndpointAddress & 0x80) {
                    d->bulk_in_ep  = ep->bEndpointAddress;
                    d->bulk_in_mps = ep->wMaxPacketSize & 0x7FF;
                    d->bulk_in_dci = ep_num * 2 + 1;
                } else {
                    d->bulk_out_ep  = ep->bEndpointAddress;
                    d->bulk_out_mps = ep->wMaxPacketSize & 0x7FF;
                    d->bulk_out_dci = ep_num * 2;
                }
            }
        }
        off += len;
    }

    if (!found_msc || !d->bulk_in_dci || !d->bulk_out_dci) return -1;

    u64 setup_setcfg = 0x00ULL | (0x09ULL << 8) | ((u64)cfg->bConfigurationValue << 16);
    if (xhci_control_no_data(d, setup_setcfg) != XHCI_OK) return -1;

    d->bulk_in_ring  = (xhci_trb_t*)dma_alloc(XHCI_RING_TRBS * sizeof(xhci_trb_t), 64);
    d->bulk_out_ring = (xhci_trb_t*)dma_alloc(XHCI_RING_TRBS * sizeof(xhci_trb_t), 64);
    if (!d->bulk_in_ring || !d->bulk_out_ring) return -1;
    d->bulk_in_enq = 0;  d->bulk_in_pcs = 1;
    d->bulk_out_enq = 0; d->bulk_out_pcs = 1;

    for (u32 i = 0; i < 33 * g_ctx_size; i++) *((u8*)d->in_ctx + i) = 0;

    u8 max_dci = (d->bulk_in_dci > d->bulk_out_dci) ? d->bulk_in_dci : d->bulk_out_dci;
    u32* icc = (u32*)d->in_ctx;
    *(icc + 0) = 0;
    *(icc + 1) = (1u << 0) | (1u << d->bulk_in_dci) | (1u << d->bulk_out_dci);

    xhci_slot_ctx_t* slot_ctx = (xhci_slot_ctx_t*)((u8*)d->in_ctx + 1 * g_ctx_size);
    slot_ctx->info1 = ((u32)max_dci << 27) | ((u32)d->speed << 20);
    slot_ctx->info2 = ((u32)d->port << 16);

    xhci_ep_ctx_t* in_ep = (xhci_ep_ctx_t*)((u8*)d->in_ctx + (d->bulk_in_dci + 1) * g_ctx_size);
    in_ep->ep_info2 = (3u << 1) | (6u << 3) | ((u32)d->bulk_in_mps << 16);
    in_ep->tr_dequeue_ptr = dma_virt_to_phys(d->bulk_in_ring) | 1u;
    in_ep->tx_info = 512;

    xhci_ep_ctx_t* out_ep = (xhci_ep_ctx_t*)((u8*)d->in_ctx + (d->bulk_out_dci + 1) * g_ctx_size);
    out_ep->ep_info2 = (3u << 1) | (2u << 3) | ((u32)d->bulk_out_mps << 16);
    out_ep->tr_dequeue_ptr = dma_virt_to_phys(d->bulk_out_ring) | 1u;
    out_ep->tx_info = 512;

    xhci_trb_t evt;
    u32 cfg_ctrl = (TRB_TYPE_CONFIG_EP << 10) | ((u32)d->slot_id << 24);
    if (xhci_send_command(dma_virt_to_phys(d->in_ctx), 0, cfg_ctrl, &evt) != XHCI_OK) {
        return -1;
    }

    u8* cap_buf = (u8*)dma_alloc(64, 64);
    u8 tur[6] = { 0x00, 0, 0, 0, 0, 0 };
    for (int retry = 0; retry < 3; retry++) {
        if (xhci_msc_scsi_cmd(d, tur, 6, 0, 0, 0) == XHCI_OK) break;
        delay_ms(20);
    }

    u8 rcap[10] = { 0x25, 0, 0, 0, 0, 0, 0, 0, 0, 0 };
    if (xhci_msc_scsi_cmd(d, rcap, 10, 1, cap_buf, 8) != XHCI_OK) {
        return -1;
    }

    u32 last_lba = ((u32)(*(cap_buf + 0)) << 24) | ((u32)(*(cap_buf + 1)) << 16) |
                   ((u32)(*(cap_buf + 2)) << 8)  |  (u32)(*(cap_buf + 3));
    u32 blk_size = ((u32)(*(cap_buf + 4)) << 24) | ((u32)(*(cap_buf + 5)) << 16) |
                   ((u32)(*(cap_buf + 6)) << 8)  |  (u32)(*(cap_buf + 7));

    d->is_msc      = 1;
    d->sectors     = (u64)last_lba + 1;
    d->sector_size = blk_size ? blk_size : 512;

    uart_write_string("[xhci-msc] USB Flash ready! sectors=");
    uart_write_dec(d->sectors);
    uart_write_string("\n");
    return 0;
}

int xhci_msc_read(xhci_usb_dev_t* d, u64 lba, u32 count, void* buf) {
    if (!d || !d->is_msc || !buf || count == 0) return -1;
    static u8* dma_sec = 0;
    if (!dma_sec) dma_sec = (u8*)dma_alloc(64 * 1024, 4096);
    if (!dma_sec) return -1;

    u8* dst = (u8*)buf;
    u32 remaining = count;
    u64 cur_lba = lba;

    while (remaining > 0) {
        u32 chunk = (remaining > 128) ? 128 : remaining;
        u32 bytes = chunk * d->sector_size;

        u8 cdb[10];
        cdb[0] = 0x28; cdb[1] = 0;
        cdb[2] = (u8)((cur_lba >> 24) & 0xFF);
        cdb[3] = (u8)((cur_lba >> 16) & 0xFF);
        cdb[4] = (u8)((cur_lba >> 8)  & 0xFF);
        cdb[5] = (u8)(cur_lba & 0xFF);
        cdb[6] = 0;
        cdb[7] = (u8)((chunk >> 8) & 0xFF);
        cdb[8] = (u8)(chunk & 0xFF);
        cdb[9] = 0;

        if (xhci_msc_scsi_cmd(d, cdb, 10, 1, dma_sec, bytes) != XHCI_OK) return -1;
        for (u32 i = 0; i < bytes; i++) *(dst + i) = *(dma_sec + i);
        dst += bytes; cur_lba += chunk; remaining -= chunk;
    }
    return 0;
}

int xhci_msc_write(xhci_usb_dev_t* d, u64 lba, u32 count, const void* buf) {
    if (!d || !d->is_msc || !buf || count == 0) return -1;
    static u8* dma_sec = 0;
    if (!dma_sec) dma_sec = (u8*)dma_alloc(64 * 1024, 4096);
    if (!dma_sec) return -1;

    const u8* src = (const u8*)buf;
    u32 remaining = count;
    u64 cur_lba = lba;

    while (remaining > 0) {
        u32 chunk = (remaining > 128) ? 128 : remaining;
        u32 bytes = chunk * d->sector_size;
        for (u32 i = 0; i < bytes; i++) *(dma_sec + i) = *(src + i);

        u8 cdb[10];
        cdb[0] = 0x2A; cdb[1] = 0;
        cdb[2] = (u8)((cur_lba >> 24) & 0xFF);
        cdb[3] = (u8)((cur_lba >> 16) & 0xFF);
        cdb[4] = (u8)((cur_lba >> 8)  & 0xFF);
        cdb[5] = (u8)(cur_lba & 0xFF);
        cdb[6] = 0;
        cdb[7] = (u8)((chunk >> 8) & 0xFF);
        cdb[8] = (u8)(chunk & 0xFF);
        cdb[9] = 0;

        if (xhci_msc_scsi_cmd(d, cdb, 10, 0, dma_sec, bytes) != XHCI_OK) return -1;
        src += bytes; cur_lba += chunk; remaining -= chunk;
    }
    return 0;
}

/* ======================= Мышь ======================= */

/* ВНИМАНИЕ: вызывается либо с запрещёнными прерываниями, либо из IRQ.
   Должна всегда завершаться записью в DB (если armed). */
static void xhci_mouse_arm_trb(xhci_usb_dev_t* d) {
    if (!d || !d->is_mouse || !d->intr_in_ring || !d->mouse_dma_buf) return;

    xhci_trb_t* trb = d->intr_in_ring + d->intr_in_enq;
    trb->param   = dma_virt_to_phys(d->mouse_dma_buf);
    trb->status  = d->intr_in_mps ? d->intr_in_mps : 8;
    trb->control = (TRB_TYPE_NORMAL << 10) | (1u << 5) | (1u << 2) |
                   (d->intr_in_pcs ? 1u : 0u);

    d->intr_in_enq++;
    if (d->intr_in_enq >= XHCI_RING_TRBS - 2) {
        xhci_trb_t* link = d->intr_in_ring + d->intr_in_enq;
        link->param   = dma_virt_to_phys(d->intr_in_ring);
        link->status  = 0;
        link->control = (TRB_TYPE_LINK << 10) | (1u << 1) |
                        (d->intr_in_pcs ? 1u : 0u);
        d->intr_in_enq = 0;
        d->intr_in_pcs ^= 1;
    }

    __asm__ volatile ("wbinvd" ::: "memory");
    *(g_db + d->slot_id) = d->intr_in_dci;

    d->mouse_armed = 1;
    g_dbg_mouse_armed++;
}

static u8 xhci_calc_intr_interval(u8 speed, u8 bInterval) {
    if (speed == 1 || speed == 2) {
        u32 microframes = (bInterval ? bInterval : 1) * 8;
        u8 exp = 3;
        while ((1u << (exp + 1)) <= microframes && exp < 10) exp++;
        return exp;
    } else {
        if (bInterval < 1) return 3;
        if (bInterval > 16) return 15;
        return bInterval - 1;
    }
}

static int xhci_setup_mouse(xhci_usb_dev_t* d) {
    u8* cfg_buf = (u8*)dma_alloc(512, 64);
    if (!cfg_buf) return -1;

    d->is_mouse      = 0;
    d->mouse_armed   = 0;
    d->intr_in_dci   = 0;
    d->intr_in_enq   = 0;
    d->intr_in_pcs   = 1;
    d->intr_in_ring  = 0;
    d->mouse_dma_buf = 0;

    uart_write_string("[xhci-mouse] setup_mouse slot=");
    uart_write_dec(d->slot_id);
    uart_write_string(" port=");
    uart_write_dec(d->port);
    uart_write_string("\n");

    u64 setup_cfg = 0x80ULL | (0x06ULL << 8) | (0x0200ULL << 16) | (255ULL << 48);
    if (xhci_control_in(d->slot_id, d->ep0_ring, &d->ep0_enq, &d->ep0_pcs,
                        setup_cfg, cfg_buf, 255) != XHCI_OK) {
        uart_write_string("[xhci-mouse] FAIL: GET_DESCRIPTOR(Config)\n");
        return -1;
    }

    usb_config_desc_t* cfg = (usb_config_desc_t*)cfg_buf;
    u16 total_len = cfg->wTotalLength;
    if (total_len > 512) total_len = 512;

    int found_mouse = 0;
    int best_m_prio = -1;
    u16 off = 0;
    while (off + 2 <= total_len) {
        u8 len  = *(cfg_buf + off);
        u8 type = *(cfg_buf + off + 1);
        if (len == 0) break;

        if (type == 4 && len >= sizeof(usb_iface_desc_t)) {
            usb_iface_desc_t* iface = (usb_iface_desc_t*)(cfg_buf + off);
            int p = -1;
            if (iface->bInterfaceClass == 0x03 && iface->bInterfaceProtocol == 0x02) p = 2;
            else if (iface->bInterfaceClass == 0x03 && iface->bInterfaceProtocol != 0x01) p = 1;

            if (p > best_m_prio) {
                best_m_prio    = p;
                found_mouse    = 1;
                d->mouse_iface = iface->bInterfaceNumber;
                d->intr_in_dci = 0;
            }
        } else if (type == 5 && found_mouse && !d->intr_in_dci && len >= sizeof(usb_ep_desc_t)) {
            usb_ep_desc_t* ep = (usb_ep_desc_t*)(cfg_buf + off);
            if ((ep->bmAttributes & 0x03) == 3 && (ep->bEndpointAddress & 0x80)) {
                u8 ep_num = ep->bEndpointAddress & 0x0F;
                d->intr_in_ep       = ep->bEndpointAddress;
                d->intr_in_mps      = ep->wMaxPacketSize & 0x7FF;
                d->intr_in_dci      = ep_num * 2 + 1;
                d->intr_in_interval = ep->bInterval;
            }
        }
        off += len;
    }

    if (!found_mouse || !d->intr_in_dci) {
        uart_write_string("[xhci-mouse] FAIL: HID mouse iface not found\n");
        return -1;
    }

    /* SET_CONFIGURATION */
    u64 setup_setcfg = 0x00ULL | (0x09ULL << 8) | ((u64)cfg->bConfigurationValue << 16);
    if (xhci_control_no_data(d, setup_setcfg) != XHCI_OK) {
        uart_write_string("[xhci-mouse] FAIL: SET_CONFIGURATION\n");
        return -1;
    }

    /* SET_PROTOCOL(Boot) — пробуем перевести в Boot-режим, но не падаем, если донгл Report-only */
    u64 setup_boot = 0x21ULL | (0x0BULL << 8) | (0x0000ULL << 16) | ((u64)d->mouse_iface << 32);
    (void)xhci_control_no_data(d, setup_boot);

    /* SET_IDLE(0) */
    u64 setup_idle = 0x21ULL | (0x0AULL << 8) | (0x0000ULL << 16) | ((u64)d->mouse_iface << 32);
    (void)xhci_control_no_data(d, setup_idle);

    /* Кольцо Interrupt IN + DMA-буфер */
    d->intr_in_ring  = (xhci_trb_t*)dma_alloc(XHCI_RING_TRBS * sizeof(xhci_trb_t), 64);
    d->mouse_dma_buf = (u8*)dma_alloc(64, 64);
    if (!d->intr_in_ring || !d->mouse_dma_buf) {
        uart_write_string("[xhci-mouse] FAIL: ring/dma alloc\n");
        return -1;
    }
    d->intr_in_enq = 0;
    d->intr_in_pcs = 1;

    for (u32 i = 0; i < 33 * g_ctx_size; i++) *((u8*)d->in_ctx + i) = 0;

    u32* icc = (u32*)d->in_ctx;
    *(icc + 0) = 0;
    *(icc + 1) = (1u << 0) | (1u << d->intr_in_dci);

    xhci_slot_ctx_t* slot_ctx = (xhci_slot_ctx_t*)((u8*)d->in_ctx + 1 * g_ctx_size);
    slot_ctx->info1 = ((u32)d->intr_in_dci << 27) | ((u32)d->speed << 20);
    slot_ctx->info2 = ((u32)d->port << 16);

    xhci_ep_ctx_t* ep_ctx = (xhci_ep_ctx_t*)((u8*)d->in_ctx + (d->intr_in_dci + 1) * g_ctx_size);
    u8 interval = xhci_calc_intr_interval(d->speed, d->intr_in_interval);
    ep_ctx->ep_info1 = ((u32)interval << 16);
    ep_ctx->ep_info2 = (3u << 1) | (7u << 3) | ((u32)d->intr_in_mps << 16);
    ep_ctx->tr_dequeue_ptr = dma_virt_to_phys(d->intr_in_ring) | 1u;
    ep_ctx->tx_info = ((u32)d->intr_in_mps << 16) | 8u;

    uart_write_string("[xhci-mouse] Configure Endpoint DCI=");
    uart_write_dec(d->intr_in_dci);
    uart_write_string(" MPS=");
    uart_write_dec(d->intr_in_mps);
    uart_write_string(" interval=");
    uart_write_dec(interval);
    uart_write_string("\n");

    xhci_trb_t evt;
    u32 cfg_ctrl = (TRB_TYPE_CONFIG_EP << 10) | ((u32)d->slot_id << 24);
    if (xhci_send_command(dma_virt_to_phys(d->in_ctx), 0, cfg_ctrl, &evt) != XHCI_OK) {
        uart_write_string("[xhci-mouse] FAIL: Configure Endpoint\n");
        return -1;
    }

    d->is_mouse = 1;
    g_mouse_present = 1;
    g_mouse_dirty = 1;

    /* Первый TRB — с запрещёнными прерываниями */
    u64 flags = irq_save();
    xhci_mouse_arm_trb(d);
    irq_restore(flags);

    uart_write_string("[xhci-mouse] USB HID Boot Mouse ready! slot=");
    uart_write_dec(d->slot_id);
    uart_write_string(" ep=0x");
    uart_write_hex(d->intr_in_ep);
    uart_write_string("\n");
    return 0;
}

/* ======================= Probe порта ======================= */
static void xhci_probe_port(u8 port_num) {
    if (g_device_count >= XHCI_MAX_DEVICES) return;

    u32 port_off = 0x400 + (u32)(port_num - 1) * 0x10;
    u32 sc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);
    if (!(sc & PORTSC_CCS)) return;

    for (int i = 0; i < g_device_count; i++) {
        if (g_devices[i].present && g_devices[i].port == port_num) return;
    }

    uart_write_string("[xhci] probe port ");
    uart_write_dec(port_num);
    uart_write_string(": resetting...\n");

    xhci_write_portsc(port_off, PORTSC_PR | PORTSC_PP);

    u32 timeout = 200;
    while (timeout--) {
        sc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);
        if (sc & PORTSC_PRC) {
            xhci_write_portsc(port_off, PORTSC_PRC | PORTSC_PP);
            break;
        }
        delay_ms(1);
    }

    sc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);
    if (!(sc & PORTSC_PED)) {
        uart_write_string("[xhci] port ");
        uart_write_dec(port_num);
        uart_write_string(": reset failed (PED=0)\n");
        return;
    }

    u8 speed = (u8)((sc & PORTSC_SPEED_MASK) >> 10);
    uart_write_string("[xhci] port ");
    uart_write_dec(port_num);
    uart_write_string(": reset ok speed=");
    uart_write_dec(speed);
    uart_write_string("\n");

    /* Критично для 2.4 ГГц беспроводных USB-приёмников мышей:
       даём радиоконтроллеру 50 мс на запуск после Port Reset */
    delay_ms(50);

    xhci_trb_t evt;
    if (xhci_send_command(0, 0, (TRB_TYPE_ENABLE_SLOT << 10), &evt) != XHCI_OK) {
        uart_write_string("[xhci] port ");
        uart_write_dec(port_num);
        uart_write_string(": Enable Slot failed\n");
        return;
    }

    u8 slot_id = (u8)((evt.control >> 24) & 0xFF);
    if (slot_id == 0 || slot_id > g_max_slots) return;

    uart_write_string("[xhci] port ");
    uart_write_dec(port_num);
    uart_write_string(": slot_id=");
    uart_write_dec(slot_id);
    uart_write_string("\n");

    void* out_ctx = dma_alloc(32 * g_ctx_size, 64);
    void* in_ctx  = dma_alloc(33 * g_ctx_size, 64);
    xhci_trb_t* ep0_ring = (xhci_trb_t*)dma_alloc(RING_TRBS * sizeof(xhci_trb_t), 64);
    if (!out_ctx || !in_ctx || !ep0_ring) return;

    *(g_dcbaa + slot_id) = dma_virt_to_phys(out_ctx);

    u16 init_mps = default_mps_for_speed(speed);
    u32 ep0_enq = 0;
    u8  ep0_pcs = 1;

    u32* icc = (u32*)in_ctx;
    *(icc + 0) = 0;
    *(icc + 1) = (1u << 0) | (1u << 1); // Add Slot (A0) + EP0 (A1)

    xhci_slot_ctx_t* slot_ctx = (xhci_slot_ctx_t*)((u8*)in_ctx + 1 * g_ctx_size);
    slot_ctx->info1 = (1u << 27) | ((u32)speed << 20);
    slot_ctx->info2 = ((u32)port_num << 16);

    xhci_ep_ctx_t* ep0_ctx = (xhci_ep_ctx_t*)((u8*)in_ctx + 2 * g_ctx_size);
    ep0_ctx->ep_info2 = (3u << 1) | (4u << 3) | ((u32)init_mps << 16);
    ep0_ctx->tr_dequeue_ptr = dma_virt_to_phys(ep0_ring) | 1u;
    ep0_ctx->tx_info = 8;

    u32 addr_ctrl = (TRB_TYPE_ADDRESS_DEV << 10) | ((u32)slot_id << 24);
    if (xhci_send_command(dma_virt_to_phys(in_ctx), 0, addr_ctrl, &evt) != XHCI_OK) {
        uart_write_string("[xhci] port ");
        uart_write_dec(port_num);
        uart_write_string(": Address Device failed\n");
        return;
    }
    delay_ms(20);

    /* 1. Читаем первые 8 байт Device Descriptor для получения реального bMaxPacketSize0 */
    u8* desc8 = (u8*)dma_alloc(64, 64);
    u64 setup_dev8 = 0x80ULL | (0x06ULL << 8) | (0x0100ULL << 16) | (8ULL << 48);
    int rc8 = xhci_control_in(slot_id, ep0_ring, &ep0_enq, &ep0_pcs, setup_dev8, desc8, 8);

    u16 mps0 = (rc8 == XHCI_OK && desc8[0] >= 8 && desc8[7] != 0) ? desc8[7] : init_mps;
    if (mps0 != 8 && mps0 != 16 && mps0 != 32 && mps0 != 64 && mps0 != 512) mps0 = init_mps;

    uart_write_string("[xhci] desc8 bMaxPacketSize0=");
    uart_write_dec(mps0);
    uart_write_string("\n");

    if (mps0 != init_mps) {
        for (u32 i = 0; i < 33 * g_ctx_size; i++) *((u8*)in_ctx + i) = 0;
        u32* eval_icc = (u32*)in_ctx;
        *(eval_icc + 1) = (1u << 1); // Evaluate EP0
        xhci_ep_ctx_t* eval_ep0 = (xhci_ep_ctx_t*)((u8*)in_ctx + 2 * g_ctx_size);
        eval_ep0->ep_info2 = (3u << 1) | (4u << 3) | ((u32)mps0 << 16);
        u32 eval_ctrl = (TRB_TYPE_EVAL_CTX << 10) | ((u32)slot_id << 24);
        xhci_send_command(dma_virt_to_phys(in_ctx), 0, eval_ctrl, &evt);
    }

    /* 2. Читаем полный 18-байтный Device Descriptor */
    usb_device_desc_t* dev_desc = (usb_device_desc_t*)dma_alloc(64, 64);
    u64 setup_dev18 = 0x80ULL | (0x06ULL << 8) | (0x0100ULL << 16) | (18ULL << 48);
    xhci_control_in(slot_id, ep0_ring, &ep0_enq, &ep0_pcs, setup_dev18, dev_desc, 18);

    uart_write_string("[xhci] desc18 VID:PID=0x");
    uart_write_hex(dev_desc->idVendor);
    uart_write_string(":0x");
    uart_write_hex(dev_desc->idProduct);
    uart_write_string(" dev_class=0x");
    uart_write_hex(dev_desc->bDeviceClass);
    uart_write_string("\n");

    /* 3. Читаем Configuration Descriptor, чтобы найти подходящий интерфейс
          (в составном USB-приёмнике мыши может быть сначала клавиатура, потом мышь) */
    u8* cfg_buf = (u8*)dma_alloc(512, 64);
    u64 setup_cfg = 0x80ULL | (0x06ULL << 8) | (0x0200ULL << 16) | (255ULL << 48);
    xhci_control_in(slot_id, ep0_ring, &ep0_enq, &ep0_pcs, setup_cfg, cfg_buf, 255);

    usb_config_desc_t* cfg = (usb_config_desc_t*)cfg_buf;
    u16 total_len = cfg->wTotalLength;
    if (total_len < 9 || total_len > 512) total_len = 255;

    int best_prio   = -1;
    u8  iface_class = 0;
    u8  iface_proto = 0;
    u16 off = 0;

    while (off + 2 <= total_len) {
        u8 len  = cfg_buf[off];
        u8 type = cfg_buf[off + 1];
        if (len == 0) break;
        if (type == 4 && len >= sizeof(usb_iface_desc_t)) {
            usb_iface_desc_t* iface = (usb_iface_desc_t*)(cfg_buf + off);
            int prio = -1;
            if (iface->bInterfaceClass == 0x08 &&
                iface->bInterfaceSubClass == 0x06 &&
                iface->bInterfaceProtocol == 0x50) {
                prio = 3; // Mass Storage
            } else if (iface->bInterfaceClass == 0x03 &&
                       iface->bInterfaceProtocol == 0x02) {
                prio = 2; // HID Boot Mouse
            } else if (iface->bInterfaceClass == 0x03 &&
                       iface->bInterfaceProtocol != 0x01) {
                prio = 1; // HID Mouse без Boot-протокола (Report protocol)
            } else if (iface->bInterfaceClass == 0x03) {
                prio = 0; // HID Keyboard
            }

            if (prio > best_prio) {
                best_prio   = prio;
                iface_class = iface->bInterfaceClass;
                iface_proto = iface->bInterfaceProtocol;
            }
        }
        off += len;
    }

    uart_write_string("[xhci] port ");
    uart_write_dec(port_num);
    uart_write_string(": routing iface_class=0x");
    uart_write_hex(iface_class);
    uart_write_string(" proto=0x");
    uart_write_hex(iface_proto);
    uart_write_string("\n");

    xhci_usb_dev_t* d = &g_devices[g_device_count];
    for (u64 i = 0; i < sizeof(xhci_usb_dev_t); i++) ((u8*)d)[i] = 0;

    d->present      = 1;
    d->port         = port_num;
    d->slot_id      = slot_id;
    d->speed        = speed;
    d->vendor_id    = dev_desc->idVendor;
    d->product_id   = dev_desc->idProduct;
    d->dev_class    = dev_desc->bDeviceClass;
    d->dev_subclass = dev_desc->bDeviceSubClass;
    d->dev_protocol = dev_desc->bDeviceProtocol;
    d->ep0_ring     = ep0_ring;
    d->ep0_enq      = ep0_enq;
    d->ep0_pcs      = ep0_pcs;
    d->in_ctx       = in_ctx;
    d->out_ctx      = out_ctx;

    if (iface_class == 0x08) {
        if (xhci_setup_msc(d) == 0) {
            g_device_count++;
        } else {
            uart_write_string("[xhci] xhci_setup_msc failed\n");
        }
    } else if (iface_class == 0x03) {
        if (xhci_setup_mouse(d) == 0) {
            g_device_count++;
        } else {
            uart_write_string("[xhci] xhci_setup_mouse failed\n");
        }
    } else {
        uart_write_string("[xhci] unsupported class\n");
    }
}

static void xhci_disconnect_port(u8 port_num) {
    int removed = 0;
    for (int i = 0; i < g_device_count; i++) {
        xhci_usb_dev_t* d = g_devices + i;
        if (d->present && d->port == port_num) {
            uart_write_string("[xhci] port ");
            uart_write_dec(port_num);
            uart_write_string(" disconnected\n");

            if (d->is_mouse) {
                g_mouse_present = 0;
                g_mouse_dirty   = 0;
            }

            if (d->slot_id > 0 && d->slot_id <= g_max_slots) {
                xhci_trb_t evt;
                u32 ctrl = (TRB_TYPE_DISABLE_SLOT << 10) | ((u32)d->slot_id << 24);
                xhci_send_command(0, 0, ctrl, &evt);
                if (g_dcbaa) *(g_dcbaa + d->slot_id) = 0;
            }

            for (int j = i; j < g_device_count - 1; j++) {
                *(g_devices + j) = *(g_devices + j + 1);
            }
            g_device_count--;
            removed = 1;
            i--;
        }
    }

    /* После Disable Slot нужно дренировать Event Ring, чтобы выровнять
       g_evt_deq/g_evt_ccs — иначе следующее устройство может не получить
       события (cycle bit desync). */
    if (removed) {
        (void)xhci_drain_event_ring(RING_TRBS, 0);
    }
}

/* Hotplug */
int xhci_poll_hotplug(void) {
    if (!g_op || g_max_ports == 0) return 0;
    int changed = 0;

    /* 1. Сначала вычитываем Event Ring (с защитой от race с IRQ) */
    xhci_drain_event_ring(RING_TRBS, 0);

    /* 2. Проверяем порты */
    for (u8 p = 1; p <= g_max_ports; p++) {
        u32 port_off = 0x400 + (u32)(p - 1) * 0x10;
        u32 portsc = mmio_read32(g_op, port_off + XHCI_PORT_PORTSC);

        int connected = (portsc & PORTSC_CCS) ? 1 : 0;
        int csc       = (portsc & PORTSC_CSC) ? 1 : 0;

        int known = 0;
        for (int i = 0; i < g_device_count; i++) {
            if (g_devices[i].present && g_devices[i].port == p) { known = 1; break; }
        }

        if (csc) xhci_write_portsc(port_off, PORTSC_CSC | PORTSC_PP);

        if (!connected) {
            if (g_pending_port == p) { g_pending_port = 0; g_pending_ticks = 0; }
            if (known) { xhci_disconnect_port(p); changed = 1; }
            continue;
        }

        if (known) {
            if (g_pending_port == p) { g_pending_port = 0; g_pending_ticks = 0; }
            continue;
        }

        if (g_pending_port != p) {
            g_pending_port  = p;
            g_pending_ticks = 15;
        } else if (g_pending_ticks > 0) {
            g_pending_ticks--;
        } else {
            g_pending_port = 0;
            uart_write_string("[xhci] hotplug detected on port ");
            uart_write_dec(p);
            uart_write_string("\n");
            xhci_probe_port(p);
            changed = 1;
        }
    }

    g_port_change_pending = 0;
    return changed;
}

/* ======================= PCI поиск xHCI ======================= */
static int pci_find_xhci(u64* out_mmio_phys) {
    for (u16 bus = 0; bus < 256; bus++) {
        for (u8 dev = 0; dev < 32; dev++) {
            u32 vd = pci_read32((u8)bus, dev, 0, 0x00);
            if ((vd & 0xFFFF) == 0xFFFF) continue;

            u8 hdr = (u8)((pci_read32((u8)bus, dev, 0, 0x0C) >> 16) & 0xFF);
            u8 max_func = (hdr & 0x80) ? 8 : 1;

            for (u8 func = 0; func < max_func; func++) {
                u32 id = pci_read32((u8)bus, dev, func, 0x00);
                if ((id & 0xFFFF) == 0xFFFF) continue;

                u32 cls = pci_read32((u8)bus, dev, func, 0x08);
                u8 cc = (u8)((cls >> 24) & 0xFF);
                u8 sc = (u8)((cls >> 16) & 0xFF);
                u8 pi = (u8)((cls >> 8)  & 0xFF);

                if (cc == XHCI_PCI_CLASS && sc == XHCI_PCI_SUBCLASS && pi == XHCI_PCI_PROGIF) {
                    u32 bar0 = pci_read32((u8)bus, dev, func, 0x10);
                    if (bar0 & 0x1) continue;

                    u64 bar = (u64)(bar0 & 0xFFFFFFF0u);
                    if (((bar0 >> 1) & 0x3) == 0x2) {
                        u32 bar1 = pci_read32((u8)bus, dev, func, 0x14);
                        bar |= ((u64)bar1 << 32);
                    }

                    u32 cmd = pci_read32((u8)bus, dev, func, 0x04);
                    cmd |= (1u << 1) | (1u << 2);
                    pci_write32((u8)bus, dev, func, 0x04, cmd);

                    g_xhci_bus  = (u8)bus;
                    g_xhci_dev  = dev;
                    g_xhci_func = func;

                    uart_write_string("[xhci] found PCI BAR=0x");
                    uart_write_hex(bar);
                    uart_write_string("\n");

                    *out_mmio_phys = bar;
                    return XHCI_OK;
                }
            }
        }
    }
    return XHCI_ERR_NODEV;
}

/* ======================= Информация о устройствах ======================= */
static const char* speed_to_str(u8 speed) {
    switch (speed) {
        case 1: return "Full-Speed (12 Mbps)";
        case 2: return "Low-Speed (1.5 Mbps)";
        case 3: return "High-Speed (480 Mbps)";
        case 4: return "SuperSpeed (5 Gbps)";
        case 5: return "SuperSpeed+ (10 Gbps)";
        default: return "Unknown";
    }
}

void xhci_dump_devices(void) {
    uart_write_string("=== xHCI Connected USB Devices ===\n");
    if (g_device_count == 0) uart_write_string("  (no devices detected)\n");
    for (int i = 0; i < g_device_count; i++) {
        xhci_usb_dev_t* d = &g_devices[i];
        uart_write_string("  [");
        uart_write_dec(i);
        uart_write_string("] Port ");
        uart_write_dec(d->port);
        uart_write_string(" Slot ");
        uart_write_dec(d->slot_id);
        uart_write_string(" | VID:PID=0x");
        uart_write_hex(d->vendor_id);
        uart_write_string(":0x");
        uart_write_hex(d->product_id);
        uart_write_string(" | ");
        uart_write_string(speed_to_str(d->speed));
        if (d->is_mouse) uart_write_string(" [mouse]");
        if (d->is_msc)   uart_write_string(" [msc]");
        uart_write_string("\n");
    }
    uart_write_string("==================================\n");
}
int xhci_get_device_count(void) { return g_device_count; }
xhci_usb_dev_t* xhci_get_device(int index) {
    if (index < 0 || index >= g_device_count) return 0;
    return &g_devices[index];
}

void xhci_irq_handler(void) {
    if (!g_op || !g_rt) return;

    /* Если сейчас идёт синхронный bulk/control transfer с флешкой,
       не сбрасываем IMAN и не трогаем Event Ring — transfer сам его вычитает */
    if (g_xhci_sync_busy) return;

    u32 sts = mmio_read32(g_op, XHCI_OP_USBSTS);
    if (sts & (1u << 3)) {
        mmio_write32(g_op, XHCI_OP_USBSTS, (1u << 3));
    }

    u32 iman = mmio_read32(g_rt, XHCI_RT_IMAN);
    if (iman & 1u) {
        mmio_write32(g_rt, XHCI_RT_IMAN, iman | 1u);
    }

    xhci_drain_event_ring(64, 1);
}

int xhci_irq_enabled(void) { return g_irq_enabled; }

/* ======================= Инициализация ======================= */
int xhci_init(void) {
    uart_write_string("[xhci] init...\n");
    g_device_count = 0;
    g_pending_port  = 0;
    g_pending_ticks = 0;
    g_port_change_pending = 0;
    g_irq_enabled = 0;
    g_mouse_present = 0;
    g_mouse_dirty = 0;
    g_dbg_evt_total = 0;
    g_dbg_mouse_evt = 0;
    g_dbg_mouse_armed = 0;

    if (!g_dma_pool) {
        u64 pages = XHCI_DMA_POOL_SIZE / 4096;
        void* phys = paging_alloc_kernel_page(pages);
        if (!phys) {
            uart_write_string("[xhci] failed to alloc DMA pages\n");
            return XHCI_ERR_GENERIC;
        }
        g_dma_pool_phys = (u64)(uptr)phys;
        g_dma_pool      = (u8*)phys;
        // Гарантируем identity-mapping в ядерной таблице страниц
        for (u64 off = 0; off < XHCI_DMA_POOL_SIZE; off += 4096) {
            paging_map_4k(g_dma_pool_phys + off, g_dma_pool_phys + off,
                          PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
        }
    }
    g_dma_pool_used = 0;

    u64 mmio_phys = 0;
    if (pci_find_xhci(&mmio_phys) != XHCI_OK) {
        uart_write_string("[xhci] controller not found\n");
        return XHCI_ERR_NODEV;
    }

    for (u64 off = 0; off < 0x10000; off += 0x1000) {
        paging_map_4k(mmio_phys + off, mmio_phys + off,
                      PTE_PRESENT | PTE_WRITABLE | PTE_NOCACHE);
    }

    g_mmio = (volatile u8*)(uptr)mmio_phys;
    g_cap  = g_mmio;

    u8 cap_len = *(volatile u8*)g_mmio;
    u32 hcs1   = mmio_read32(g_mmio, XHCI_CAP_HCSPARAMS1);
    u32 hcs2   = mmio_read32(g_mmio, XHCI_CAP_HCSPARAMS2);
    u32 hcc1   = mmio_read32(g_mmio, XHCI_CAP_HCCPARAMS1);
    u32 dboff  = mmio_read32(g_mmio, XHCI_CAP_DBOFF) & ~0x3u;
    u32 rtsoff = mmio_read32(g_mmio, XHCI_CAP_RTSOFF) & ~0x1Fu;

    g_op = g_mmio + cap_len;
    g_rt = g_mmio + rtsoff;
    g_db = (volatile u32*)(g_mmio + dboff);

    g_max_slots = (u8)(hcs1 & 0xFF);
    g_max_ports = (u8)((hcs1 >> 24) & 0xFF);
    g_ctx_size  = (hcc1 & (1u << 2)) ? 64 : 32;

    xhci_take_bios_ownership(hcc1);

    u32 usbcmd = mmio_read32(g_op, XHCI_OP_USBCMD);
    mmio_write32(g_op, XHCI_OP_USBCMD, usbcmd & ~USBCMD_RS);
    u64 loops = 50000000;
    while (loops-- && !(mmio_read32(g_op, XHCI_OP_USBSTS) & USBSTS_HCH)) {
        __asm__ volatile ("pause");
    }

    mmio_write32(g_op, XHCI_OP_USBCMD, USBCMD_HCRST);
    loops = 50000000;
    while (loops--) {
        u32 cmd = mmio_read32(g_op, XHCI_OP_USBCMD);
        u32 sts = mmio_read32(g_op, XHCI_OP_USBSTS);
        if (!(cmd & USBCMD_HCRST) && !(sts & USBSTS_CNR)) break;
        __asm__ volatile ("pause");
    }

    xhci_intel_phy_host_mode(hcc1);

    mmio_write32(g_op, XHCI_OP_CONFIG, g_max_slots);

    g_dcbaa = (u64*)dma_alloc((g_max_slots + 1) * sizeof(u64), 64);
    if (!g_dcbaa) return XHCI_ERR_GENERIC;

    u32 max_sp = ((hcs2 >> 21) & 0x1F) | (((hcs2 >> 27) & 0x1F) << 5);
    if (max_sp > 0) {
        u64* sp_array = (u64*)dma_alloc(max_sp * sizeof(u64), 64);
        if (!sp_array) return XHCI_ERR_GENERIC;
        for (u32 i = 0; i < max_sp; i++) {
            void* page = dma_alloc(4096, 4096);
            if (!page) return XHCI_ERR_GENERIC;
            *(sp_array + i) = dma_virt_to_phys(page);
        }
        *g_dcbaa = dma_virt_to_phys(sp_array);
    }

    mmio_write64(g_op, XHCI_OP_DCBAAP, dma_virt_to_phys(g_dcbaa));

    g_cmd_ring = (xhci_trb_t*)dma_alloc(RING_TRBS * sizeof(xhci_trb_t), 64);
    if (!g_cmd_ring) return XHCI_ERR_GENERIC;
    g_cmd_enq = 0;
    g_cmd_pcs = 1;
    mmio_write64(g_op, XHCI_OP_CRCR, dma_virt_to_phys(g_cmd_ring) | 1u);

    g_evt_ring = (xhci_trb_t*)dma_alloc(RING_TRBS * sizeof(xhci_trb_t), 64);
    xhci_erst_entry_t* erst = (xhci_erst_entry_t*)dma_alloc(sizeof(xhci_erst_entry_t), 64);
    if (!g_evt_ring || !erst) return XHCI_ERR_GENERIC;

    g_evt_deq = 0;
    g_evt_ccs = 1;
    erst->ring_seg_base = dma_virt_to_phys(g_evt_ring);
    erst->ring_seg_size = RING_TRBS;

    mmio_write32(g_rt, XHCI_RT_ERSTSZ, 1);
    mmio_write64(g_rt, XHCI_RT_ERDP, dma_virt_to_phys(g_evt_ring));
    mmio_write64(g_rt, XHCI_RT_ERSTBA, dma_virt_to_phys(erst));

    mmio_write32(g_op, XHCI_OP_USBCMD, USBCMD_RS);
    loops = 50000000;
    while (loops-- && (mmio_read32(g_op, XHCI_OP_USBSTS) & USBSTS_HCH)) {
        __asm__ volatile ("pause");
    }

    xhci_enable_interrupts(g_xhci_bus, g_xhci_dev, g_xhci_func);

    /* Уменьшаем moderation до ~250 мкс (1000 * 250нс), чтобы мышь не задерживалась */
    mmio_write32(g_rt, XHCI_RT_IMOD, 1000u);
    mmio_write32(g_rt, XHCI_RT_IMAN, IMAN_IE | IMAN_IP);

    {
        u32 cmd2 = mmio_read32(g_op, XHCI_OP_USBCMD);
        cmd2 |= USBCMD_INTE;
        mmio_write32(g_op, XHCI_OP_USBCMD, cmd2);
    }

    for (u8 p = 1; p <= g_max_ports; p++) {
        u32 off = 0x400 + (u32)(p - 1) * 0x10;
        xhci_write_portsc(off, PORTSC_PP);
    }
    delay_ms(20);

    for (u8 p = 1; p <= g_max_ports; p++) xhci_probe_port(p);

    /* Дренируем любые события, накопившиеся при инициализации, и сбрасываем EHB */
    xhci_drain_event_ring(RING_TRBS, 0);

    xhci_dump_devices();
    return XHCI_OK;
}

/* ======================= Обработка событий мыши ======================= */
/* ВНИМАНИЕ: вызывается либо с запрещёнными прерываниями, либо из IRQ.
   В конце вызывает xhci_mouse_arm_trb, которая пишет в DB. */
static void xhci_handle_mouse_event(xhci_trb_t* evt) {
    if (!evt || !g_mouse_present) return;

    u8 slot_id = (u8)((evt->control >> 24) & 0xFF);
    u8 ep_id   = (u8)((evt->control >> 16) & 0x1F);

    for (int i = 0; i < g_device_count; i++) {
        xhci_usb_dev_t* d = &g_devices[i];
        if (d->present && d->is_mouse && d->slot_id == slot_id && d->intr_in_dci == ep_id) {
            __asm__ volatile ("wbinvd" ::: "memory");
            u8 comp = (u8)((evt->status >> 24) & 0xFF);
            u32 rem = evt->status & 0xFFFFFFu;
            u16 mps = d->intr_in_mps ? d->intr_in_mps : 8;
            u32 received = (mps > rem) ? (mps - rem) : 0;

            if (comp == TRB_COMP_SUCCESS || comp == TRB_COMP_SHORT_PACKET) {
                u8* buf     = d->mouse_dma_buf;
                u8  buttons = 0;
                int dx = 0, dy = 0, wheel = 0;

                if (received >= 7 && (buf[0] == 0x01 || buf[0] == 0x02)) {
                    /* Беспроводной USB-приёмник (Yichip 3151:1020 и аналоги) в HID Report-режиме:
                       buf[0] = Report ID (0x01)
                       buf[1] = кнопки (биты 0..2)
                       buf[2..3] = 16-битный знаковый dx (или 12-битный при малых смещениях)
                       buf[4..5] = 16-битный знаковый dy
                       buf[6] = колесо прокрутки */
                    buttons = buf[1] & 0x07;
                    i16 dx16 = (i16)((u16)buf[2] | ((u16)buf[3] << 8));
                    i16 dy16 = (i16)((u16)buf[4] | ((u16)buf[5] << 8));
                    dx = (int)dx16;
                    dy = (int)dy16;
                    wheel = (int)(i8)buf[6];
                } else if (received == 6) {
                    /* 6-байтный 16-битный пакет без Report ID */
                    buttons = buf[0] & 0x07;
                    i16 dx16 = (i16)((u16)buf[1] | ((u16)buf[2] << 8));
                    i16 dy16 = (i16)((u16)buf[3] | ((u16)buf[4] << 8));
                    dx = (int)dx16;
                    dy = (int)dy16;
                    wheel = (int)(i8)buf[5];
                } else {
                    /* Стандартный 3/4-байтный HID Boot Mouse пакет */
                    buttons = buf[0] & 0x07;
                    dx = (int)(i8)buf[1];
                    dy = (int)(i8)buf[2];
                    if (received >= 4) wheel = (int)(i8)buf[3];
                }

                u8 newly_pressed = (u8)(buttons & ~g_mouse_state.buttons);
                if (newly_pressed) {
                    g_mouse_click_latch |= newly_pressed;
                }
                g_mouse_state.buttons = buttons;
                g_mouse_dirty = 1;

                g_mouse_state.x      += dx;
                g_mouse_state.y      += dy;
                g_mouse_state.wheel   = (i8)wheel;

                if (g_mouse_state.x < 0) g_mouse_state.x = 0;
                if (g_mouse_state.y < 0) g_mouse_state.y = 0;
                if (g_mouse_state.x >= g_mouse_state.max_x) g_mouse_state.x = g_mouse_state.max_x - 1;
                if (g_mouse_state.y >= g_mouse_state.max_y) g_mouse_state.y = g_mouse_state.max_y - 1;

                g_mouse_dirty = 1;
                g_dbg_mouse_evt++;
            }

            /* Переармируем TRB в любом случае, чтобы следующее событие тоже пришло */
            d->mouse_armed = 0;
            xhci_mouse_arm_trb(d);
            break;
        }
    }
}

int xhci_has_mouse(void) { return g_mouse_present; }

void xhci_mouse_get_state(usb_mouse_state_t* out_state) {
    if (out_state) *out_state = g_mouse_state;
}

int xhci_mouse_poll(usb_mouse_state_t* out_state) {
    if (!g_mouse_present) return 0;
    if (!g_xhci_sync_busy) {
        xhci_drain_event_ring(32, 0);
    }
    if (g_mouse_dirty || g_mouse_click_latch) {
        g_mouse_dirty = 0;
        if (out_state) {
            *out_state = g_mouse_state;
            out_state->buttons |= g_mouse_click_latch;
        }
        g_mouse_click_latch = 0;
        return 1;
    }
    return 0;
}

int xhci_has_pending_hotplug(void) {
    return g_port_change_pending != 0;
}

int xhci_mouse_has_event(void) {
    return g_mouse_present && g_mouse_dirty;
}