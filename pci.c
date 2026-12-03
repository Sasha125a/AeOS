// pci.c — Legacy PCI scanning via 0xCF8/0xCFC, вывод в UART.
#include "pci.h"
#include "uart.h"

// ------------------------------------------------------------------
// I/O порты для legacy PCI Config Space
// ------------------------------------------------------------------
#define PCI_CONFIG_ADDR  0xCF8
#define PCI_CONFIG_DATA  0xCFC

// Смещения стандартного заголовка типа 0
#define PCI_VENDOR_ID     0x00
#define PCI_DEVICE_ID     0x02
#define PCI_COMMAND       0x04
#define PCI_STATUS        0x06
#define PCI_REVISION_ID   0x08
#define PCI_PROG_IF       0x09
#define PCI_SUBCLASS      0x0A
#define PCI_CLASS         0x0B
#define PCI_HEADER_TYPE   0x0E
#define PCI_BAR0          0x10

// ------------------------------------------------------------------
// in/out — свои, чтобы не зависеть от interrupts.c
// ------------------------------------------------------------------
static inline void outl(u16 port, u32 val) {
    __asm__ volatile ("outl %0, %1" : : "a"(val), "d"(port));
}
static inline u32 inl(u16 port) {
    u32 ret;
    __asm__ volatile ("inl %1, %0" : "=a"(ret) : "d"(port));
    return ret;
}

void pci_write16(u8 bus, u8 dev, u8 func, u8 reg_off, u16 val) {
    u8 aligned = reg_off & 0xFC;
    u32 shift = (reg_off & 2) * 8;
    u32 v = pci_read32(bus, dev, func, aligned);
    v &= ~(0xFFFFu << shift);
    v |= ((u32)val << shift);
    pci_write32(bus, dev, func, aligned, v);
}

// ------------------------------------------------------------------
// Формирование адреса Config Space
//   bit 31    = enable
//   bits 30-24 = reserved (0)
//   bits 23-16 = bus
//   bits 15-11 = device
//   bits 10-8  = function
//   bits 7-2   = register (dword index)
//   bits 1-0   = 0
// ------------------------------------------------------------------
static u32 pci_make_addr(u8 bus, u8 dev, u8 func, u8 reg_off) {
    return (1u << 31)
         | ((u32)bus  << 16)
         | ((u32)(dev  & 0x1F) << 11)
         | ((u32)(func & 0x07) << 8)
         | ((u32)(reg_off & 0xFC));
}

u32 pci_read32(u8 bus, u8 dev, u8 func, u8 reg_off) {
    outl(PCI_CONFIG_ADDR, pci_make_addr(bus, dev, func, reg_off));
    return inl(PCI_CONFIG_DATA);
}

void pci_write32(u8 bus, u8 dev, u8 func, u8 reg_off, u32 val) {
    outl(PCI_CONFIG_ADDR, pci_make_addr(bus, dev, func, reg_off));
    outl(PCI_CONFIG_DATA, val);
}

u16 pci_read16(u8 bus, u8 dev, u8 func, u8 reg_off) {
    u32 v = pci_read32(bus, dev, func, reg_off & 0xFC);
    return (u16)((v >> ((reg_off & 2) * 8)) & 0xFFFF);
}

u8 pci_read8(u8 bus, u8 dev, u8 func, u8 reg_off) {
    u32 v = pci_read32(bus, dev, func, reg_off & 0xFC);
    return (u8)((v >> ((reg_off & 3) * 8)) & 0xFF);
}

// ------------------------------------------------------------------
// Быстрые декодеры имени класса — чтобы лог был читабельным
// ------------------------------------------------------------------
static const char* class_name(u8 cls, u8 sub, u8 prog_if) {
    switch (cls) {
        case 0x00:
            switch (sub) {
                case 0x00: return "Unclassified";
                case 0x01: return "VGA (legacy, Unclassified)";
                default:   return "Unclassified";
            }
        case 0x01:
            switch (sub) {
                case 0x01: return "IDE Controller";
                case 0x06: return "SATA Controller (AHCI/IDE)";
                case 0x08: return "NVMe Controller";
                default:   return "Mass Storage";
            }
        case 0x02:
            return "Network Controller";
        case 0x03:
            if (sub == 0x00 && prog_if == 0x00) return "VGA (VGA compat)";
            if (sub == 0x00) return "Display (VGA)";
            if (sub == 0x80) return "Display (other)";
            return "Display Controller";
        case 0x04:
            return "Multimedia";
        case 0x05:
            return "Memory Controller";
        case 0x06:
            switch (sub) {
                case 0x00: return "Host Bridge";
                case 0x01: return "ISA Bridge";
                case 0x04: return "PCI-to-PCI Bridge";
                case 0x80: return "Other Bridge";
                default:   return "Bridge";
            }
        case 0x07:
            return "Serial Bus (USB/etc.)";
        case 0x08:
            return "System Peripheral";
        case 0x09:
            return "Input Device";
        case 0x0A:
            return "Docking Station";
        case 0x0B:
            return "Processor";
        case 0x0C:
            return "Serial Bus";
        case 0x0D:
            return "Wireless";
        case 0x0E:
            return "Intelligent I/O";
        case 0x0F:
            return "Satellite";
        case 0x10:
            return "Encryption";
        case 0x11:
            return "Signal Processing";
        case 0x12:
            return "Processing Accelerator";
        case 0x13:
            return "Non-Essential Instrumentation";
        case 0xFF:
            return "Unassigned";
        default:
            return "Unknown";
    }
}

static void uart_put_dec_padded(u64 v, int width) {
    char buf[24];
    int i = 0;
    if (v == 0) buf[i++] = '0';
    else while (v) { buf[i++] = '0' + (v % 10); v /= 10; }
    while (i < width) buf[i++] = '0';
    while (i > 0) uart_write_char(buf[--i]);
}

static void uart_hex8(u8 v) {
    static const char h[] = "0123456789abcdef";
    uart_write_char(h[(v >> 4) & 0xF]);
    uart_write_char(h[v & 0xF]);
}

static void uart_hex16(u16 v) {
    static const char h[] = "0123456789abcdef";
    for (int i = 12; i >= 0; i -= 4) uart_write_char(h[(v >> i) & 0xF]);
}

// ------------------------------------------------------------------
// Печать одного device/function
// ------------------------------------------------------------------
static void pci_dump_device(u8 bus, u8 dev, u8 func) {
    u16 vendor = pci_read16(bus, dev, func, PCI_VENDOR_ID);
    if (vendor == 0xFFFF) return;              // нет устройства
    u16 device = pci_read16(bus, dev, func, PCI_DEVICE_ID);
    u8  cls    = pci_read8 (bus, dev, func, PCI_CLASS);
    u8  sub    = pci_read8 (bus, dev, func, PCI_SUBCLASS);
    u8  prog   = pci_read8 (bus, dev, func, PCI_PROG_IF);
    u8  hdr    = pci_read8 (bus, dev, func, PCI_HEADER_TYPE);

    uart_write_string("[pci] ");
    uart_put_dec_padded(bus,  2);
    uart_write_char(':'); uart_put_dec_padded(dev,  2);
    uart_write_char('.'); uart_write_char('0' + func);
    uart_write_string("  ");

    uart_write_string("id=0x");  uart_hex16(vendor);
    uart_write_char(':');        uart_hex16(device);
    uart_write_string("  class=0x");
    uart_hex8(cls); uart_hex8(sub); uart_hex8(prog);
    uart_write_string("  hdr=0x"); uart_hex8(hdr);
    uart_write_string("  ("); uart_write_string(class_name(cls, sub, prog));
    uart_write_string(")\n");
}

// ------------------------------------------------------------------
// Сканирование одной функции
// ------------------------------------------------------------------
static int pci_scan_func(u8 bus, u8 dev, u8 func) {
    u16 vendor = pci_read16(bus, dev, func, PCI_VENDOR_ID);
    if (vendor == 0xFFFF) return 0;
    pci_dump_device(bus, dev, func);
    return 1;
}

// ------------------------------------------------------------------
// Сканирование устройства (с multi-function)
// ------------------------------------------------------------------
static int pci_scan_device(u8 bus, u8 dev) {
    u8 hdr0 = pci_read8(bus, dev, 0, PCI_HEADER_TYPE);
    int found = pci_scan_func(bus, dev, 0);
    if ((hdr0 & 0x80) && found) {
        for (u8 f = 1; f < 8; f++) found += pci_scan_func(bus, dev, f);
    }
    return found;
}

// ------------------------------------------------------------------
// Публичное сканирование всей шины
// ------------------------------------------------------------------
int pci_init(void) {
    uart_write_string("[pci] scanning bus 0..255, dev 0..31, func 0..7...\n");

    int total = 0;
    int buses_with_devices = 0;

    for (u32 bus = 0; bus < 256; bus++) {
        int bus_found = 0;
        for (u8 dev = 0; dev < 32; dev++) {
            bus_found += pci_scan_device((u8)bus, dev);
        }
        if (bus_found > 0) {
            buses_with_devices++;
            total += bus_found;
        }
    }

    uart_write_string("[pci] scan complete: devices=");
    uart_write_dec(total);
    uart_write_string("  buses_with_devices=");
    uart_write_dec(buses_with_devices);
    uart_write_string("\n");
    return total;
}

void pci_dump(void) {
    pci_init();
}

// ------------------------------------------------------------------
// Управление PCI Command Register (Memory Space / Bus Master)
// ------------------------------------------------------------------
void pci_enable_memory_space(u8 bus, u8 dev, u8 func) {
    u16 cmd = pci_read16(bus, dev, func, PCI_COMMAND);
    if ((cmd & PCI_CMD_MEMORY_SPACE) == 0) {
        cmd |= PCI_CMD_MEMORY_SPACE;
        pci_write16(bus, dev, func, PCI_COMMAND, cmd);
    }
}

void pci_enable_bus_master(u8 bus, u8 dev, u8 func) {
    u16 cmd = pci_read16(bus, dev, func, PCI_COMMAND);
    if ((cmd & PCI_CMD_BUS_MASTER) == 0) {
        cmd |= PCI_CMD_BUS_MASTER;
        pci_write16(bus, dev, func, PCI_COMMAND, cmd);
    }
}

// Проходит по всем PCI-to-PCI мостам, ведущим к целевой шине target_bus,
// и включает на них Memory Space + Bus Master (иначе MMIO/DMA пакетам мост не даст пройти).
static void pci_enable_upstream_bridges(u8 target_bus) {
    if (target_bus == 0) return;

    for (u32 b = 0; b < 256; b++) {
        for (u8 d = 0; d < 32; d++) {
            u16 vendor0 = pci_read16((u8)b, d, 0, PCI_VENDOR_ID);
            if (vendor0 == 0xFFFF) continue;

            u8 hdr0 = pci_read8((u8)b, d, 0, PCI_HEADER_TYPE);
            u8 max_f = (hdr0 & 0x80) ? 8 : 1;

            for (u8 f = 0; f < max_f; f++) {
                if (f > 0 && pci_read16((u8)b, d, f, PCI_VENDOR_ID) == 0xFFFF) continue;

                u8 hdr_type = pci_read8((u8)b, d, f, PCI_HEADER_TYPE) & 0x7F;
                // Header Type 1 = PCI-to-PCI Bridge
                if (hdr_type == 1) {
                    u8 sec_bus = pci_read8((u8)b, d, f, 0x19); // Secondary Bus Number
                    u8 sub_bus = pci_read8((u8)b, d, f, 0x1A); // Subordinate Bus Number

                    if (target_bus >= sec_bus && target_bus <= sub_bus) {
                        u16 bcmd = pci_read16((u8)b, d, f, PCI_COMMAND);
                        u16 need = PCI_CMD_MEMORY_SPACE | PCI_CMD_BUS_MASTER;
                        if ((bcmd & need) != need) {
                            pci_write16((u8)b, d, f, PCI_COMMAND, bcmd | need);
                            uart_write_string("[pci] enabled bridge ");
                            uart_put_dec_padded(b, 2); uart_write_char(':');
                            uart_put_dec_padded(d, 2); uart_write_char('.');
                            uart_write_char('0' + f);
                            uart_write_string(" for bus ");
                            uart_write_dec(target_bus);
                            uart_write_string("\n");
                        }
                    }
                }
            }
        }
    }
}

void pci_enable_device(u8 bus, u8 dev, u8 func) {
    if (pci_read16(bus, dev, func, PCI_VENDOR_ID) == 0xFFFF) return;

    // 1. Включаем пропуск MMIO и DMA на родительских PCIe Root Port / Bridge
    pci_enable_upstream_bridges(bus);

    // 2. Включаем Memory Space и Bus Master на самом устройстве
    u16 cmd = pci_read16(bus, dev, func, PCI_COMMAND);
    u16 new_cmd = cmd | PCI_CMD_MEMORY_SPACE | PCI_CMD_BUS_MASTER;
    if (new_cmd != cmd) {
        pci_write16(bus, dev, func, PCI_COMMAND, new_cmd);
    }

    // 3. Контрольное чтение для проверки, что биты применились аппаратно
    u16 verify = pci_read16(bus, dev, func, PCI_COMMAND);
    uart_write_string("[pci] enable ");
    uart_put_dec_padded(bus, 2); uart_write_char(':');
    uart_put_dec_padded(dev, 2); uart_write_char('.');
    uart_write_char('0' + func);
    uart_write_string(" cmd: 0x"); uart_hex16(cmd);
    uart_write_string(" -> 0x"); uart_hex16(verify);
    uart_write_string("\n");
}

int pci_enable_msi(u8 bus, u8 dev, u8 func, u8 vector, u8 apic_id) {
    u16 status = pci_read16(bus, dev, func, 0x06);
    if ((status & (1 << 4)) == 0) return -1; // Нет списка Capabilities

    u8 cap_ptr = pci_read8(bus, dev, func, 0x34) & 0xFC;
    while (cap_ptr != 0) {
        u8 cap_id = pci_read8(bus, dev, func, cap_ptr);
        if (cap_id == 0x05) { // MSI Capability
            u16 msg_ctrl = pci_read16(bus, dev, func, cap_ptr + 2);
            int is_64bit = (msg_ctrl & (1 << 7)) != 0;

            u32 addr_lo = 0xFEE00000U | ((u32)apic_id << 12);
            pci_write32(bus, dev, func, cap_ptr + 4, addr_lo);

            if (is_64bit) {
                pci_write32(bus, dev, func, cap_ptr + 8, 0);
                pci_write16(bus, dev, func, cap_ptr + 12, (u16)vector);
            } else {
                pci_write16(bus, dev, func, cap_ptr + 8, (u16)vector);
            }

            // Отключаем Legacy INTx в PCI Command Register (бит 10 = Interrupt Disable)
            u16 cmd = pci_read16(bus, dev, func, 0x04);
            cmd |= (1 << 10) | (1 << 2); // Interrupt Disable + Bus Master
            pci_write16(bus, dev, func, 0x04, cmd);

            // Включаем MSI (бит 0 = MSI Enable) и ставим 1 вектор (биты 6:4 = 0)
            msg_ctrl &= ~(0x7 << 4);
            msg_ctrl |= 0x01;
            pci_write16(bus, dev, func, cap_ptr + 2, msg_ctrl);
            return 0;
        }
        cap_ptr = pci_read8(bus, dev, func, cap_ptr + 1) & 0xFC;
    }
    return -1;
}