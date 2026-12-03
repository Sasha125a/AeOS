// pci.h — Legacy PCI Configuration Space access (CF8/CFC)
#ifndef PCI_H
#define PCI_H

#include "boot_info.h"

typedef unsigned char  u8;
typedef unsigned short u16;
typedef unsigned int   u32;

// Инициализация: сканирует всю шину и печатает найденные устройства в UART.
// Возвращает количество найденных устройств (включая multi-function).
int pci_init(void);

// Низкоуровневый доступ (32-битные регистры)
u32 pci_read32(u8 bus, u8 dev, u8 func, u8 reg_off);
void pci_write32(u8 bus, u8 dev, u8 func, u8 reg_off, u32 val);

// Удобные аксессоры
u16 pci_read16(u8 bus, u8 dev, u8 func, u8 reg_off);
u8  pci_read8 (u8 bus, u8 dev, u8 func, u8 reg_off);

// Публичный дамп (можно вызвать из shell/kernel позже)
void pci_dump(void);

int pci_enable_msi(u8 bus, u8 dev, u8 func, u8 vector, u8 apic_id);
void pci_write16(u8 bus, u8 dev, u8 func, u8 reg_off, u16 val);

// Биты регистра PCI_COMMAND (смещение 0x04)
#define PCI_CMD_IO_SPACE         (1U << 0)  // Разрешение I/O портов
#define PCI_CMD_MEMORY_SPACE     (1U << 1)  // Разрешение MMIO (BAR)
#define PCI_CMD_BUS_MASTER       (1U << 2)  // Разрешение DMA (Bus Master)
#define PCI_CMD_INTX_DISABLE     (1U << 10) // Отключение Legacy INTx

// Включение Memory Space (MMIO) для устройства
void pci_enable_memory_space(u8 bus, u8 dev, u8 func);

// Включение Bus Master (DMA) для устройства
void pci_enable_bus_master(u8 bus, u8 dev, u8 func);

// Включение одновременно Memory Space + Bus Master (и проверка/включение на мостах вверх по иерархии)
void pci_enable_device(u8 bus, u8 dev, u8 func);

#endif // PCI_H