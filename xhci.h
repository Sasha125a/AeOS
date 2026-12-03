#ifndef XHCI_H
#define XHCI_H

#include "boot_info.h"

#define XHCI_PCI_CLASS      0x0C
#define XHCI_PCI_SUBCLASS   0x03
#define XHCI_PCI_PROGIF     0x30

#define XHCI_OK             0
#define XHCI_ERR_GENERIC    (-1)
#define XHCI_ERR_NODEV      (-2)
#define XHCI_ERR_TIMEOUT    (-3)
#define XHCI_ERR_TRB        (-4)
#define XHCI_ERR_IO         (-5)

#define XHCI_MAX_DEVICES    32
#define XHCI_RING_TRBS      64

typedef struct {
    u64 param;
    u32 status;
    u32 control;
} __attribute__((packed)) xhci_trb_t;

typedef struct {
    u8  present;
    u8  port;
    u8  slot_id;
    u8  speed;
    u16 vendor_id;
    u16 product_id;
    u8  dev_class;
    u8  dev_subclass;
    u8  dev_protocol;

    /* USB Mass Storage */
    u8  is_msc;
    u8  iface_num;
    u8  bulk_in_ep;
    u8  bulk_out_ep;
    u16 bulk_in_mps;
    u16 bulk_out_mps;
    u8  bulk_in_dci;
    u8  bulk_out_dci;

    xhci_trb_t* ep0_ring;
    u32 ep0_enq;
    u8  ep0_pcs;

    xhci_trb_t* bulk_in_ring;
    u32 bulk_in_enq;
    u8  bulk_in_pcs;

    xhci_trb_t* bulk_out_ring;
    u32 bulk_out_enq;
    u8  bulk_out_pcs;

    void* in_ctx;
    void* out_ctx;

    u64 sectors;
    u32 sector_size;

    /* USB HID Boot Mouse */
    u8  is_mouse;
    u8  mouse_armed;   /* NEW: TRB уже стоит в кольце, ждём событие */
    u8  mouse_iface;
    u8  intr_in_ep;
    u16 intr_in_mps;
    u8  intr_in_dci;
    u8  intr_in_interval;

    xhci_trb_t* intr_in_ring;
    u32 intr_in_enq;
    u8  intr_in_pcs;
    u8* mouse_dma_buf;
} xhci_usb_dev_t;

int  xhci_init(void);
int  xhci_get_device_count(void);
xhci_usb_dev_t* xhci_get_device(int index);
void xhci_dump_devices(void);

int  xhci_poll_hotplug(void);

int  xhci_msc_read(xhci_usb_dev_t* dev, u64 lba, u32 count, void* buf);
int  xhci_msc_write(xhci_usb_dev_t* dev, u64 lba, u32 count, const void* buf);

typedef struct {
    int x;
    int y;
    int max_x;
    int max_y;
    u8  buttons;
    i8  wheel;
} usb_mouse_state_t;

int  xhci_mouse_poll(usb_mouse_state_t* out_state);
int  xhci_has_mouse(void);
void xhci_mouse_get_state(usb_mouse_state_t* out_state);
void xhci_mouse_set_bounds(int width, int height);

void xhci_irq_handler(void);
extern void asm_xhci_stub(void);
int  xhci_irq_enabled(void);

int  xhci_has_pending_hotplug(void);
int  xhci_mouse_has_event(void);

/* Отладка */
void xhci_dbg_stats(void);

#endif /* XHCI_H */