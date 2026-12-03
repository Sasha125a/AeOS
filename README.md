# AeOS

> A hobby x86-64 operating system written from scratch in C and assembly,
> booting via UEFI and running a user-space window manager (`wm.elf`)
> on top of a custom paging, VFS, and scheduler subsystem.

![AeOS boot splash](docs/screenshots/boot-splash.png)

## ✨ Features

- **UEFI boot** with GOP framebuffer, boots on real hardware and QEMU/OVMF
- **ACPI**: RSDT/XSDT parsing, FADT, MADT, IOAPIC setup, ACPI S5 shutdown
- **Memory**: 2 MiB paging, separate kernel alloc region, runtime-services mapping
- **Storage**: AHCI (SATA) → FAT32 → VFS with multiple mounted filesystems
- **Userspace**: ELF loader, ring 3, syscalls, preemptive scheduler
- **Input**: PS/2 keyboard, xHCI USB (incl. mouse)
- **Boot splash** with centered logo and status line
- **Log autosave**: every `uart_write_*` call is appended to a file on FAT32
- **PCI** enumeration, QCA9377 Wi-Fi driver (work in progress)

## 🖼 Screenshots

| Boot splash | Window manager |
|---|---|
| ![](docs/screenshots/boot-splash.png) | ![](docs/screenshots/wm.png) |

## 🚀 Building & running

Dependencies: `clang`/`gcc`, `nasm`, `qemu-system-x86_64`, `ovmf`, `mtools`.

```bash
git clone https://github.com/<you>/aeos
cd aeos
make            # builds BOOTX64.EFI + disk image
make run        # runs in QEMU with OVMF
