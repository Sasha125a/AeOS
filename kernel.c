// kernel.c — UEFI-ядро с GOP, PS/2-клавиатурой и boot splash.
// Терминал удалён. До запуска wm.elf показывается анимация загрузки.
#include "boot_info.h"
#include "graphics.h"
#include "interrupts.h"
#include "keyboard.h"
#include "uart.h"
#include "paging.h"
#include "ahci.h"
#include "fat32.h"
#include "vfs.h"
#include "elf.h"
#include "usermode.h"
#include "pci.h"
#include "xhci.h"
#include "sched.h"
#include "klog_win.h"
#include "pmm.h"
#include "acpi.h"
#include "qca9377.h"
#include "log_autosave.h"

extern void kthread_digit_logger(void* arg);

/* Глобалы для gpu.c */
u64 g_fb_phys_global = 0;
u64 g_fb_size_global = 0;

// ======================= EFI-специфичные типы =======================
typedef void*              EFI_HANDLE;
typedef unsigned long long EFI_STATUS;

#define EFI_SUCCESS 0
#define EFI_BUFFER_TOO_SMALL 5

typedef enum {
    EfiResetCold, EfiResetWarm, EfiResetShutdown, EfiResetPlatformSpecific
} EFI_RESET_TYPE;

typedef struct {
    UINT64 Signature; UINT32 Revision; UINT32 HeaderSize;
    UINT32 CRC32; UINT32 Reserved;
} EFI_TABLE_HEADER;

typedef struct {
    UINT32 Data1; UINT16 Data2; UINT16 Data3; UINT8 Data4[8];
} EFI_GUID;

typedef struct {
    UINTN Reset; UINTN OutputString; UINTN TestString;
    UINTN QueryMode; UINTN SetMode; UINTN SetAttribute;
    UINTN ClearScreen; UINTN SetCursorPosition;
    UINTN EnableCursor; UINTN Mode;
} SIMPLE_TEXT_OUTPUT_PROTOCOL;

typedef struct {
    UINTN Reset; UINTN ReadKeyStroke; UINTN WaitForKey;
} EFI_SIMPLE_TEXT_INPUT_PROTOCOL;

typedef struct { UINT16 ScanCode; UINT16 UnicodeChar; } EFI_INPUT_KEY;

typedef struct {
    UINT32 RedMask; UINT32 GreenMask; UINT32 BlueMask; UINT32 ReservedMask;
} EFI_PIXEL_BITMASK;

typedef enum {
    PixelRedGreenBlueReserved8BitPerColor,
    PixelBlueGreenRedReserved8BitPerColor,
    PixelBitMask, PixelBltOnly, PixelFormatMax
} EFI_GRAPHICS_PIXEL_FORMAT;

typedef struct {
    UINT32 Version; UINT32 HorizontalResolution; UINT32 VerticalResolution;
    EFI_GRAPHICS_PIXEL_FORMAT PixelFormat;
    EFI_PIXEL_BITMASK PixelInformation;
    UINT32 PixelsPerScanLine;
} EFI_GRAPHICS_OUTPUT_MODE_INFORMATION;

typedef struct {
    UINT32 MaxMode; UINT32 Mode;
    EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* Info;
    UINTN SizeOfInfo;
    UINT64 FrameBufferBase; UINTN FrameBufferSize;
} EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE;

typedef struct {
    UINTN QueryMode; UINTN SetMode; UINTN Blt;
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE* Mode;
} EFI_GRAPHICS_OUTPUT_PROTOCOL;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    UINTN GetTime; UINTN SetTime; UINTN GetWakeupTime; UINTN SetWakeupTime;
    UINTN SetVirtualAddressMap; UINTN ConvertPointer;
    UINTN GetVariable; UINTN GetNextVariableName; UINTN SetVariable;
    UINTN GetNextHighMonotonicCount; UINTN ResetSystem;
} EFI_RUNTIME_SERVICES;

typedef struct {
    UINT32 Type; UINT32 Pad;
    UINT64 PhysicalStart; UINT64 VirtualStart;
    UINT64 NumberOfPages; UINT64 Attribute;
} EFI_MEMORY_DESCRIPTOR;

#define EfiReservedMemoryType 0
#define EfiLoaderCode 1
#define EfiLoaderData 2
#define EfiBootServicesCode 3
#define EfiBootServicesData 4
#define EfiRuntimeServicesCode 5
#define EfiRuntimeServicesData 6
#define EfiConventionalMemory 7
#define EfiUnusableMemory 8
#define EfiACPIReclaimMemory 9
#define EfiACPIMemoryNVS 10
#define EfiMemoryMappedIO 11
#define EfiMemoryMappedIOPortSpace 12
#define EfiPalCode 13
#define EfiPersistentMemory 14

static const char* mem_type_name(UINT32 t) {
    switch (t) {
        case EfiReservedMemoryType:      return "Reserved";
        case EfiLoaderCode:              return "LoaderCode";
        case EfiLoaderData:              return "LoaderData";
        case EfiBootServicesCode:        return "BootSvcCode";
        case EfiBootServicesData:        return "BootSvcData";
        case EfiRuntimeServicesCode:     return "RTSvcCode";
        case EfiRuntimeServicesData:     return "RTSvcData";
        case EfiConventionalMemory:      return "Conventional";
        case EfiUnusableMemory:          return "Unusable";
        case EfiACPIReclaimMemory:       return "ACPIReclaim";
        case EfiACPIMemoryNVS:           return "ACPINVS";
        case EfiMemoryMappedIO:          return "MMIO";
        case EfiMemoryMappedIOPortSpace: return "MMIO_Port";
        case EfiPalCode:                 return "PalCode";
        case EfiPersistentMemory:        return "Persistent";
        default:                         return "Unknown";
    }
}

typedef struct {
    EFI_TABLE_HEADER Hdr;
    UINTN RaiseTPL; UINTN RestoreTPL; UINTN AllocatePages; UINTN FreePages;
    UINTN GetMemoryMap; UINTN AllocatePool; UINTN FreePool;
    UINTN CreateEvent; UINTN SetTimer; UINTN WaitForEvent; UINTN SignalEvent;
    UINTN CloseEvent; UINTN CheckEvent;
    UINTN InstallProtocolInterface; UINTN ReinstallProtocolInterface;
    UINTN UninstallProtocolInterface; UINTN HandleProtocol;
    UINTN Reserved; UINTN RegisterProtocolNotify;
    UINTN LocateHandle; UINTN LocateDevicePath;
    UINTN InstallConfigurationTable;
    UINTN LoadImage; UINTN StartImage; UINTN Exit; UINTN UnloadImage;
    UINTN ExitBootServices; UINTN GetNextMonotonicCount;
    UINTN Stall; UINTN SetWatchdogTimer;
    UINTN ConnectController; UINTN DisconnectController;
    UINTN OpenProtocol; UINTN CloseProtocol; UINTN OpenProtocolInformation;
    UINTN ProtocolsPerHandle; UINTN LocateHandleBuffer; UINTN LocateProtocol;
    UINTN InstallMultipleProtocolInterfaces;
    UINTN UninstallMultipleProtocolInterfaces;
    UINTN CalculateCrc32; UINTN CopyMem; UINTN SetMem;
    UINTN CreateEventEx;
} EFI_BOOT_SERVICES;

typedef struct {
    EFI_TABLE_HEADER Hdr;
    UINT16* FirmwareVendor; UINT32 FirmwareRevision; UINT32 _pad0;
    EFI_HANDLE ConsoleInHandle;
    EFI_SIMPLE_TEXT_INPUT_PROTOCOL* ConIn;
    EFI_HANDLE ConsoleOutHandle;
    SIMPLE_TEXT_OUTPUT_PROTOCOL* ConOut;
    EFI_HANDLE StandardErrorHandle;
    SIMPLE_TEXT_OUTPUT_PROTOCOL* StdErr;
    void* RuntimeServices;
    EFI_BOOT_SERVICES* BootServices;
    UINTN NumberOfTableEntries;
    void* ConfigurationTable;
} EFI_SYSTEM_TABLE;

static EFI_GUID GuidGop = { 0x9042A9DE, 0x23DC, 0x4A38,
                            {0x96,0xFB,0x7A,0xDE,0xD0,0x80,0x51,0x6A} };

static EFI_GUID GuidAcpi20 = { 0x8868E871, 0xE4F1, 0x11D3,
                               {0xBC,0x22,0x00,0x80,0xC7,0x3C,0x88,0x81} };

// В начало kernel.c рядом с GuidAcpi20:
static EFI_GUID GuidAcpi10 = { 0xEB9D2D30, 0x2D88, 0x11D3,
                               {0x9A,0x16,0x00,0x90,0x27,0x3F,0xC1,0x4D} };

// ======================= ConOut helper (до EBS) =======================
typedef EFI_STATUS (*OUT_FN)(SIMPLE_TEXT_OUTPUT_PROTOCOL*, UINT16*);
static void con_puts(SIMPLE_TEXT_OUTPUT_PROTOCOL* con, const UINT16* s) {
    if (!con) return;
    ((OUT_FN)con->OutputString)(con, (UINT16*)s);
}

// ======================= Function pointers =======================
typedef EFI_STATUS (*tLocateProtocol)(EFI_GUID*, void*, void**);
typedef EFI_STATUS (*tQueryMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL*, UINT32,
                                 UINTN*, EFI_GRAPHICS_OUTPUT_MODE_INFORMATION**);
typedef EFI_STATUS (*tSetMode)(EFI_GRAPHICS_OUTPUT_PROTOCOL*, UINT32);
typedef EFI_STATUS (*tResetSystem)(EFI_RESET_TYPE, EFI_STATUS, UINTN, void*);
typedef EFI_STATUS (*tGetMemoryMap)(UINTN*, EFI_MEMORY_DESCRIPTOR*,
                                    UINTN*, UINTN*, UINT32*);
typedef EFI_STATUS (*tAllocatePool)(int, UINTN, void**);
typedef EFI_STATUS (*tFreePool)(void*);
typedef EFI_STATUS (*tExitBootServices)(EFI_HANDLE, UINTN);

// ======================= Утилиты преобразования =======================
UINTN u64_to_str(UINT64 v, char* out) {
    char tmp[21]; int i = 0;
    if (v == 0) tmp[i++] = '0';
    else while (v) { tmp[i++] = (char)('0' + (v % 10)); v /= 10; }
    UINTN n = 0;
    while (i > 0) out[n++] = tmp[--i];
    out[n] = 0;
    return n;
}
static UINTN u64_to_hex(UINT64 v, char* out, int digits) {
    UINTN n = 0;
    for (int i = digits - 1; i >= 0; i--) {
        int d = (int)((v >> (i * 4)) & 0xF);
        out[n++] = (char)((d < 10) ? '0' + d : 'a' + d - 10);
    }
    out[n] = 0;
    return n;
}
static UINTN str_append(char* dst, UINTN pos, const char* src) {
    while (*src) dst[pos++] = *src++;
    dst[pos] = 0;
    return pos;
}

// ======================= Цвета / boot splash =======================
#define CHAR_W   8
#define CHAR_H   8

static UINT32 g_boot_fg = 0;
static UINT32 g_boot_bg = 0;
static UINT32 g_boot_dim = 0;
static int    g_boot_spinner = 0;

static u32 make_color(u32 rgb, UINT32 pixel_format) {
    UINT8 r = (rgb >> 16) & 0xFF;
    UINT8 g = (rgb >> 8)  & 0xFF;
    UINT8 b = (rgb)       & 0xFF;
    if (pixel_format == PixelRedGreenBlueReserved8BitPerColor)
        return ((u32)r) | ((u32)g << 8) | ((u32)b << 16);
    return ((u32)b) | ((u32)g << 8) | ((u32)r << 16);
}

static void boot_splash_init(UINT32 pixfmt) {
    g_boot_bg  = make_color(0x000000, pixfmt);
    g_boot_fg  = make_color(0x00E0E0E0, pixfmt);
    g_boot_dim = make_color(0x00406080, pixfmt);
    clear_screen(g_boot_bg);
}

static void boot_splash_draw(const char* status) {
    UINT32 w = graphics_get_width();
    UINT32 h = graphics_get_height();

    clear_screen(g_boot_bg);

    /* Заголовок по центру */
    const char* title = "AeOS";
    int tw = 0;
    while (title[tw]) tw++;
    UINT32 tx = (w - (UINT32)(tw * CHAR_W)) / 2;
    UINT32 ty = h / 2 - 40;
    draw_string(title, tx, ty, g_boot_fg);

    /* Спиннер под заголовком */
    static const char spin[4] = { '|', '/', '-', '\\' };
    char sp[2] = { spin[g_boot_spinner & 3], 0 };
    g_boot_spinner++;
    UINT32 sx = (w - CHAR_W) / 2;
    UINT32 sy = h / 2 - 10;
    draw_string(sp, sx, sy, g_boot_fg);

    /* Статус ниже */
    if (status) {
        int sl = 0;
        while (status[sl]) sl++;
        UINT32 stx = (w - (UINT32)(sl * CHAR_W)) / 2;
        UINT32 sty = h / 2 + 10;
        draw_string(status, stx, sty, g_boot_dim);
    }

    /* Тонкая линия внизу */
    draw_rect(0, h - 2, w, 2, g_boot_dim);
    // klog_win_redraw();
}

static void boot_splash_step(const char* status) {
    boot_splash_draw(status);
}

// ======================= Публичные no-op заглушки для syscall-диспетчера =======================
void term_putc_public(char c) { (void)c; }
void term_clear_public(void)  { }
void term_puts_public(const char* s) { (void)s; }
void term_erase_char_public(void) { }

// ======================= Глобальные указатели =======================
static EFI_SIMPLE_TEXT_INPUT_PROTOCOL* gConIn  = 0;
static SIMPLE_TEXT_OUTPUT_PROTOCOL*    gConOut = 0;
static EFI_RUNTIME_SERVICES*           gRT     = 0;
static EFI_BOOT_SERVICES*              gBS     = 0;
static EFI_HANDLE                      gImageHandle = 0;

static UINTN gResetSystemPhys = 0;
static u64 gRsdpPhys = 0;
static u64 g_fb_phys = 0;
static u64 g_fb_size = 0;

// ======================= ACPI: поиск таблиц =======================
static inline void outw_port(u16 port, u16 val) {
    __asm__ volatile ("outw %0, %1" : : "a"(val), "Nd"(port));
}
static inline void outb_port(u16 port, u8 val) {
    __asm__ volatile ("outb %0, %1" : : "a"(val), "Nd"(port));
}

static int acpi_checksum_ok(const u8* p, u32 len) {
    u8 sum = 0;
    for (u32 i = 0; i < len; i++) sum = (u8)(sum + p[i]);
    return sum == 0;
}

static u64 acpi_get_sdt(const u8* rsdp, int* out_use_xsdt) {
    if (!rsdp) return 0;
    if (!(rsdp[0]=='R'&&rsdp[1]=='S'&&rsdp[2]=='D'&&rsdp[3]==' '&&
          rsdp[4]=='P'&&rsdp[5]=='T'&&rsdp[6]=='R'&&rsdp[7]==' '))
        return 0;

    u8 revision = rsdp[15];
    if (revision >= 2) {
        *out_use_xsdt = 1;
        return *(const u64*)(rsdp + 24);
    } else {
        *out_use_xsdt = 0;
        return (u64)(*(const u32*)(rsdp + 16));
    }
}

static u64 acpi_find_table_by_sig(const char sig[4], int validate_checksum) {
    if (!gRsdpPhys) return 0;
    const u8* rsdp = (const u8*)(uptr)gRsdpPhys;

    int use_xsdt = 0;
    u64 sdt_addr = acpi_get_sdt(rsdp, &use_xsdt);
    if (!sdt_addr) return 0;

    const u8* sdt = (const u8*)(uptr)sdt_addr;
    u32 length = *(const u32*)(sdt + 4);
    if (length < 36 || length > 1024 * 1024) return 0;

    u32 entries_off = 36;
    u32 entry_size  = use_xsdt ? 8 : 4;
    u32 entries = (length - entries_off) / entry_size;
    if (entries > 64) entries = 64;

    for (u32 i = 0; i < entries; i++) {
        u64 addr;
        if (use_xsdt) addr = *(const u64*)(sdt + entries_off + i * 8);
        else          addr = (u64)(*(const u32*)(sdt + entries_off + i * 4));
        if (!addr) continue;
        const u8* t = (const u8*)(uptr)addr;
        if (t[0]==sig[0] && t[1]==sig[1] && t[2]==sig[2] && t[3]==sig[3]) {
            if (validate_checksum) {
                u32 tlen = *(const u32*)(t + 4);
                if (tlen < 36 || tlen > 1024 * 1024) continue;
                if (!acpi_checksum_ok(t, tlen)) continue;
            }
            return addr;
        }
    }
    return 0;
}

static const u8* acpi_find_fadt(void) {
    u64 addr = acpi_find_table_by_sig("FACP", 1);
    return addr ? (const u8*)(uptr)addr : 0;
}

static u64 acpi_find_madt_phys(void) {
    return acpi_find_table_by_sig("APIC", 1);
}

// ======================= ACPI shutdown (S5) =======================
static int acpi_shutdown_s5(void) {
    const u8* fadt = acpi_find_fadt();
    if (!fadt) { uart_write_string("[acpi] FADT not found\n"); return -1; }

    u32 pm1a_cnt = *(const u32*)(fadt + 64);
    u32 pm1b_cnt = *(const u32*)(fadt + 68);
    u8  pm1_cnt_len = *(const u8*)(fadt + 89);
    if (pm1_cnt_len == 0) pm1_cnt_len = 2;

    if (!pm1a_cnt) { uart_write_string("[acpi] PM1a_CNT_BLK=0\n"); return -1; }

    uart_write_string("[acpi] PM1a_CNT=0x");
    uart_write_hex(pm1a_cnt);
    uart_write_string(" PM1b_CNT=0x");
    uart_write_hex(pm1b_cnt);
    uart_write_string("\n");

    u16 slp_typ_s5 = 5;
    u16 val = (u16)((slp_typ_s5 << 10) | (1 << 13));

    if (pm1_cnt_len == 2) {
        outw_port((u16)pm1a_cnt, val);
        if (pm1b_cnt) outw_port((u16)pm1b_cnt, val);
    } else {
        outb_port((u16)pm1a_cnt, (u8)(val & 0xFF));
        if (pm1b_cnt) outb_port((u16)pm1b_cnt, (u8)(val & 0xFF));
    }
    return 0;
}

// ======================= Выключение / перезагрузка =======================
void do_shutdown(void) {
    uart_write_string("[+] Shutdown requested\n");

    if (gResetSystemPhys) {
        uart_write_string("[+] Calling UEFI ResetSystem(Shutdown) @ 0x");
        uart_write_hex(gResetSystemPhys);
        uart_write_string("\n");
        tResetSystem ResetSystem = (tResetSystem)gResetSystemPhys;
        ResetSystem(EfiResetShutdown, EFI_SUCCESS, 0, 0);
        uart_write_string("[!] ResetSystem(Shutdown) returned\n");
    } else {
        uart_write_string("[!] ResetSystem pointer not saved\n");
    }

    uart_write_string("[+] Trying ACPI S5 shutdown...\n");
    if (acpi_shutdown_s5() == 0) {
        uart_write_string("[+] ACPI S5 write done (should power off)\n");
        for (volatile int i = 0; i < 10000000; i++) __asm__ volatile ("pause");
    }

    uart_write_string("[!] Shutdown failed\n");
}

static void do_reboot(void) {
    uart_write_string("[+] Reboot requested\n");
    if (!gResetSystemPhys) {
        return;
    }
    tResetSystem ResetSystem = (tResetSystem)gResetSystemPhys;
    ResetSystem(EfiResetCold, EFI_SUCCESS, 0, 0);
    uart_write_string("[!] ResetSystem(Cold) returned\n");
}

// ======================= Обновление FB из GOP =======================
static void update_fb_from_gop(EFI_GRAPHICS_OUTPUT_PROTOCOL* gop) {
    EFI_GRAPHICS_OUTPUT_PROTOCOL_MODE* mode = gop->Mode;
    if (!mode || !mode->Info || !mode->FrameBufferBase) return;

    u32* fb  = (u32*)(UINTN)mode->FrameBufferBase;
    u32  w   = mode->Info->HorizontalResolution;
    u32  h   = mode->Info->VerticalResolution;
    u32  pitch = mode->Info->PixelsPerScanLine;   // pitch в ПИКСЕЛЯХ
    UINT32 pixfmt = (UINT32)mode->Info->PixelFormat;

    g_fb_phys_global = (u64)mode->FrameBufferBase;
    g_fb_size_global = (u64)mode->FrameBufferSize;

    graphics_init(fb, w, h);
    graphics_set_pitch(pitch);   // graphics.c ожидает пиксели, не байты — совпадает
    boot_splash_init(pixfmt);

    uart_write_string("[gop] fb=0x");
    uart_write_hex((u64)mode->FrameBufferBase);
    uart_write_string(" ");
    uart_write_dec(w);
    uart_write_string("x");
    uart_write_dec(h);
    uart_write_string(" pitch=");
    uart_write_dec(pitch);
    uart_write_string(" fmt=");
    uart_write_dec(pixfmt);
    uart_write_string("\n");
}

// ======================= Маппинг runtime-регионов прошивки =======================
static void map_runtime_regions(EFI_MEMORY_DESCRIPTOR* map, UINTN count, UINTN desc_size)
{
    u8* pp = (u8*)map;
    int mapped = 0;
    for (UINTN i = 0; i < count; i++) {
        EFI_MEMORY_DESCRIPTOR* d = (EFI_MEMORY_DESCRIPTOR*)(pp + i * desc_size);

        int need = 0;
        switch (d->Type) {
            case EfiRuntimeServicesCode:
            case EfiRuntimeServicesData:
            case EfiACPIReclaimMemory:
            case EfiACPIMemoryNVS:
            case EfiReservedMemoryType:
            case EfiMemoryMappedIO:
            case EfiMemoryMappedIOPortSpace:
                need = 1;
                break;
            default: break;
        }
        if (!need) continue;

        u64 start = d->PhysicalStart;
        u64 end   = start + d->NumberOfPages * 4096ULL;
        u64 a = start & ~(PAGE_SIZE_2M - 1);
        u64 b = (end + PAGE_SIZE_2M - 1) & ~(PAGE_SIZE_2M - 1);

        for (u64 p = a; p < b; p += PAGE_SIZE_2M) {
            u64 flags = PTE_PRESENT | PTE_WRITABLE;
            if (d->Type == EfiMemoryMappedIO ||
                d->Type == EfiMemoryMappedIOPortSpace) {
                flags |= PTE_NOCACHE;
            }
            paging_map_2m(p, p, flags);
            mapped++;
        }
    }
    uart_write_string("[paging] runtime regions mapped: ");
    uart_write_dec(mapped);
    uart_write_string(" x 2MB\n");
}

static int boot_exec_from_last_fs(const char* filename) {
    int fs_total = vfs_get_mount_count();

    for (int i = fs_total - 1; i >= 0; i--) {
        if (vfs_chdir_fs(i) != 0) continue;

        u8 probe[16];
        if (vfs_read_file_to_buf(filename, probe, sizeof(probe)) > 0) {
            if (elf_exec(filename) >= 0) {
                sched_set_last_user_exec_info(filename, i);
                return i;
            }
        }
        if (vfs_chdir("programs") == 0) {
            if (vfs_read_file_to_buf(filename, probe, sizeof(probe)) > 0) {
                if (elf_exec(filename) >= 0) {
                    char fullpath[64] = "programs/";
                    int p = 9, k = 0;
                    while (filename[k] && p < 63) fullpath[p++] = filename[k++];
                    fullpath[p] = 0;

                    sched_set_last_user_exec_info(fullpath, i);
                    vfs_chdir("..");
                    return i;
                }
            }
            vfs_chdir("..");
        }

        vfs_leave_fs();
    }
    return -1;
}

// ======================= efi_main =======================
EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable)
{
    gImageHandle = ImageHandle;
    gConIn  = SystemTable->ConIn;
    gConOut = SystemTable->ConOut;
    gRT     = (EFI_RUNTIME_SERVICES*)SystemTable->RuntimeServices;
    gBS     = SystemTable->BootServices;

    con_puts(gConOut, (UINT16[]){'A','e','O','S',':',' ','s','t','a','r','t','\r','\n',0});
    uart_init();
    uart_write_string("AeOS: kernel start v2\n");

    if (gRT && gRT->ResetSystem) {
        gResetSystemPhys = gRT->ResetSystem;
        uart_write_string("[+] ResetSystem phys=0x");
        uart_write_hex(gResetSystemPhys);
        uart_write_string("\n");
    }

    if (SystemTable->ConfigurationTable && SystemTable->NumberOfTableEntries) {
        struct { EFI_GUID guid; void* table; } *ct =
            (void*)SystemTable->ConfigurationTable;
        u64 rsdp_v1 = 0;

        for (UINTN i = 0; i < SystemTable->NumberOfTableEntries; i++) {
            EFI_GUID* g = &ct[i].guid;
            if (g->Data1 == GuidAcpi20.Data1 &&
                g->Data2 == GuidAcpi20.Data2 &&
                g->Data3 == GuidAcpi20.Data3) {
                gRsdpPhys = (u64)(uptr)ct[i].table;
                break;
            }
            if (g->Data1 == GuidAcpi10.Data1 &&
                g->Data2 == GuidAcpi10.Data2 &&
                g->Data3 == GuidAcpi10.Data3) {
                rsdp_v1 = (u64)(uptr)ct[i].table;
            }
        }
        if (!gRsdpPhys && rsdp_v1) gRsdpPhys = rsdp_v1;
    }

    if (acpi_init(gRsdpPhys) == ACPI_OK) {
        acpi_dump_all();
        acpi_disable_iommu();

        acpi_sdt_header_t* madt = acpi_find_table("APIC");
        if (madt) {
            interrupts_set_madt((u64)(uptr)madt);
        }
    }

    {
        u64 madt = acpi_find_madt_phys();
        if (madt) {
            uart_write_string("[+] MADT @ 0x");
            uart_write_hex(madt);
            uart_write_string("\n");
            interrupts_set_madt(madt);
        } else {
            uart_write_string("[!] MADT not found, IOAPIC will use fallback\n");
        }
    }

    // -------- GOP --------
    tLocateProtocol LocateProtocol = (tLocateProtocol)gBS->LocateProtocol;
    EFI_GRAPHICS_OUTPUT_PROTOCOL* gop = 0;
    EFI_STATUS st = LocateProtocol(&GuidGop, 0, (void**)&gop);
    if (st != EFI_SUCCESS || !gop) {
        uart_write_string("[!] GOP not found\n");
        for (;;) __asm__ __volatile__("hlt");
    }

    tQueryMode QueryMode = (tQueryMode)gop->QueryMode;
    tSetMode   SetMode   = (tSetMode)gop->SetMode;

    UINT32 maxMode = 0, maxPixels = 0;
    if (gop->Mode) {
        UINT32 modeCount = gop->Mode->MaxMode;
        for (UINT32 m = 0; m < modeCount; m++) {
            UINTN infoSize = 0;
            EFI_GRAPHICS_OUTPUT_MODE_INFORMATION* info = 0;
            if (QueryMode(gop, m, &infoSize, &info) != EFI_SUCCESS || !info) continue;
            UINT32 pix = info->HorizontalResolution * info->VerticalResolution;
            if (pix > maxPixels) { maxPixels = pix; maxMode = m; }
        }
    }
    SetMode(gop, maxMode);

    if (gop->Mode && gop->Mode->FrameBufferBase) {
        g_fb_phys = gop->Mode->FrameBufferBase;
        g_fb_size = gop->Mode->FrameBufferSize;
    }

    update_fb_from_gop(gop);

    if (gop->Mode && gop->Mode->Info && gop->Mode->FrameBufferBase) {
        klog_win_init(gop->Mode->FrameBufferBase,
                      gop->Mode->Info->HorizontalResolution,
                      gop->Mode->Info->VerticalResolution,
                      gop->Mode->Info->PixelsPerScanLine);
    }

    uart_write_string("Resolution: ");
    uart_write_dec(graphics_get_width());
    uart_write_string(" x ");
    uart_write_dec(graphics_get_height());
    uart_write_string("\n");

    boot_splash_step("Loading...");

    // -------- Карта памяти --------
    tGetMemoryMap GetMemoryMap = (tGetMemoryMap)gBS->GetMemoryMap;
    tAllocatePool AllocatePool = (tAllocatePool)gBS->AllocatePool;
    tFreePool     FreePool     = (tFreePool)gBS->FreePool;

    UINTN mapSize = 0, mapKey = 0, descSize = 0; UINT32 descVer = 0;
    GetMemoryMap(&mapSize, 0, &mapKey, &descSize, &descVer);
    if (!mapSize || !descSize) {
        uart_write_string("[!] Cannot get memory map size\n");
        for (;;) __asm__ __volatile__("hlt");
    }
    mapSize += 4 * descSize;
    void* memMapBuf = 0;
    st = AllocatePool(EfiLoaderData, mapSize, &memMapBuf);
    if (st != EFI_SUCCESS || !memMapBuf) {
        uart_write_string("[!] AllocatePool for memmap failed\n");
        for (;;) __asm__ __volatile__("hlt");
    }
    st = GetMemoryMap(&mapSize, (EFI_MEMORY_DESCRIPTOR*)memMapBuf,
                      &mapKey, &descSize, &descVer);
    if (st != EFI_SUCCESS) {
        uart_write_string("[!] GetMemoryMap failed\n");
        for (;;) __asm__ __volatile__("hlt");
    }
    UINTN memMapCount = mapSize / descSize;

    // ============================================================
    //  Ищем свободный регион EfiConventionalMemory <3 GiB
    // ============================================================
    u64 kalloc_start = 0;
    u64 kalloc_size  = 0;
    {
        const u64 LIMIT = 0xC0000000ULL;
        const u64 NEED  = 64ULL * 1024 * 1024;

        UINT8* pp2 = (UINT8*)memMapBuf;
        for (UINTN i = 0; i < memMapCount; i++) {
            EFI_MEMORY_DESCRIPTOR* d =
                (EFI_MEMORY_DESCRIPTOR*)(pp2 + i * descSize);
            if (d->Type != EfiConventionalMemory) continue;

            u64 ps = d->PhysicalStart;
            u64 sz = d->NumberOfPages * 4096ULL;
            if (ps >= LIMIT) continue;

            u64 avail_end = ps + sz;
            if (avail_end > LIMIT) avail_end = LIMIT;
            u64 avail = avail_end - ps;
            if (avail < NEED) continue;

            if (avail > kalloc_size) {
                kalloc_start = ps;
                kalloc_size  = avail;
            }
        }

        if (kalloc_start) {
            if (kalloc_size > 512ULL * 1024 * 1024)
                kalloc_size = 512ULL * 1024 * 1024;
            uart_write_string("[+] kalloc region from EfiConventionalMemory: 0x");
            uart_write_hex(kalloc_start);
            uart_write_string(" size=");
            uart_write_dec(kalloc_size / (1024 * 1024));
            uart_write_string(" MB\n");
        } else {
            uart_write_string("[!] no EfiConventionalMemory <3GiB for kalloc\n");
        }
    }

    // -------- Финальный GetMemoryMap и ExitBootServices --------
    UINT8 localMapBuf[16384];
    UINTN localMapSize = sizeof(localMapBuf);
    UINTN finalMapKey = 0, finalDescSize = 0; UINT32 finalDescVer = 0;
    st = GetMemoryMap(&localMapSize, (EFI_MEMORY_DESCRIPTOR*)localMapBuf,
                      &finalMapKey, &finalDescSize, &finalDescVer);
    if (st != EFI_SUCCESS) {
        uart_write_string("[!] Final GetMemoryMap failed\n");
        for (;;) __asm__ __volatile__("hlt");
    }

    uart_write_string("[+] Calling ExitBootServices, mapKey=");
    uart_write_hex(finalMapKey);
    uart_write_string("\n");

    tExitBootServices ExitBootServices = (tExitBootServices)gBS->ExitBootServices;
    st = ExitBootServices(gImageHandle, finalMapKey);
    if (st != EFI_SUCCESS) {
        uart_write_string("[!] ExitBootServices failed\n");
        for (;;) __asm__ __volatile__("hlt");
    }

    uart_write_string("[+] ExitBootServices completed\n");

    // ============================================================
    //  После EBS.
    // ============================================================
    {
        u64 kstart = 0x100000ULL;
        u64 kend   = kstart + 2ULL * 1024 * 1024;

        paging_init(g_fb_phys, g_fb_size, kstart, kend);

        if (kalloc_start) {
            u64 lim = 0xC0000000ULL;
            u64 end = kalloc_start + kalloc_size;
            if (end > lim) end = lim;
            kalloc_size = end - kalloc_start;

            uart_write_string("[+] kalloc region from EfiConventionalMemory: 0x");
            uart_write_hex(kalloc_start);
            uart_write_string(" size=");
            uart_write_dec(kalloc_size / (1024 * 1024));
            uart_write_string(" MB\n");

            paging_set_kernel_alloc_region(kalloc_start, end);
        }

        paging_dump();

        map_runtime_regions((EFI_MEMORY_DESCRIPTOR*)memMapBuf,
                            memMapCount, descSize);

        if (gResetSystemPhys) {
            u64 phys_check = paging_virt_to_phys(gResetSystemPhys);
            uart_write_string("[paging] ResetSystem phys=0x");
            uart_write_hex(gResetSystemPhys);
            uart_write_string(" -> mapped phys=0x");
            uart_write_hex(phys_check);
            uart_write_string("\n");
        }

        FreePool(memMapBuf);
        memMapBuf = 0;
    }

    // ============================================================
    //  Инициализация подсистем.
    // ============================================================
    boot_splash_step("Initializing interrupts...");
    interrupts_init();
    /*
    boot_splash_step("Initializing IOMMU...");
    {
        u64 dmar = acpi_find_table_by_sig("DMAR", 1);
        u64 ivrs = acpi_find_table_by_sig("IVRS", 1);
        if (iommu_init(dmar, ivrs) == 0) {
            iommu_dump();
        }
    } */

    boot_splash_step("Initializing USB...");
    xhci_init();
    xhci_mouse_set_bounds((int)graphics_get_width(), (int)graphics_get_height());

    boot_splash_step("Initializing keyboard...");
    keyboard_init();

    boot_splash_step("Scanning SATA...");
    {
        int rc = ahci_init();
        if (rc == AHCI_OK) {
            uart_write_string("[+] AHCI initialized\n");
            ahci_dump();
        } else {
            uart_write_string("[!] AHCI not available\n");
        }

        if (vfs_init() == 0) {
            /* Автосохранение логов: fs2 -> fs1 -> fs0 (первый найденный).
               Регистрирует хук в uart, который дописывает каждый вывод
               в FILE на выбранном разделе (буферизация + flush по '\n'). */
            if (log_autosave_start() == 0) {
                uart_write_string("[log] autosave enabled\n");
            } else {
                uart_write_string("[log] autosave: no fs2/fs1/fs0, disabled\n");
            }
        }
    }
    interrupts_enable();

    uart_write_string("[+] Interrupts + keyboard enabled\n");

    boot_splash_step("Scanning PCI...");
    int pci_count = pci_init();
    (void)pci_count;

    boot_splash_step("Initializing Wi-Fi (QCA9377)...");
    qca9377_init();

    // -------- Планировщик и автозапуск WM --------
    boot_splash_step("Initializing scheduler...");
    sched_init();

    int fs_total = vfs_get_mount_count();
    uart_write_string("[boot] total mounted FAT32 filesystems: ");
    uart_write_dec(fs_total);
    uart_write_string(" (searching from last fs");
    if (fs_total > 0) uart_write_dec(fs_total - 1);
    else uart_write_dec(0);
    uart_write_string(" down to fs0)\n");

    static const char* autostart_files[] = {
        "wm.elf",
        0
    };

    int launched = 0;
    int primary_fs = -1;

    boot_splash_step("Starting window manager...");
    for (int f = 0; autostart_files[f] != 0; f++) {
        int found_fs = boot_exec_from_last_fs(autostart_files[f]);
        if (found_fs >= 0) {
            if (f == 0) {
                launched = 1;
                primary_fs = found_fs;
            }
        }
    }

    if (primary_fs >= 0) {
        vfs_chdir_fs(primary_fs);
    }

    if (!launched) {
        boot_splash_step("WM not found - halting");
        uart_write_string("[boot] wm.elf not found, halting\n");
        for (;;) __asm__ __volatile__("hlt");
    }

    boot_splash_step("Ready");
    sched_yield();

    for (;;) {
        sched_reap_zombies();
        sched_process_restarts();
        sched_yield();
        __asm__ __volatile__("hlt");
    }

    return EFI_SUCCESS;
}