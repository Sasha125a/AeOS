// Минимальный UEFI-загрузчик без заголовков.
// Ищет \kernel.efi в корне первого SimpleFS, загружает и стартует.
// ВАРИАНТ 1: ручной PE-загрузчик с принудительным размещением ниже 2 ГБ.
// ВАРИАНТ 2: LoadImage с AllocateMaxAddress и проверкой ImageBase.

// ======================= Базовые типы =======================
typedef unsigned char      UINT8;
typedef unsigned short     UINT16;
typedef unsigned int       UINT32;
typedef unsigned long long UINT64;
typedef signed long long   INT64;
typedef unsigned long long UINTN;
typedef unsigned long long EFI_STATUS;
typedef void*              EFI_HANDLE;
typedef UINT64             EFI_PHYSICAL_ADDRESS;

#define EFI_SUCCESS           0
#define EFI_NOT_FOUND         14
#define EFI_LOAD_ERROR        1
#define EFI_OUT_OF_RESOURCES  9
#define EFI_INVALID_PARAMETER 2

// ======================= EFI_TABLE_HEADER =======================
typedef struct {
    UINT64 Signature;
    UINT32 Revision;
    UINT32 HeaderSize;
    UINT32 CRC32;
    UINT32 Reserved;
} EFI_TABLE_HEADER;

// ======================= EFI_GUID =======================
typedef struct {
    UINT32 Data1;
    UINT16 Data2;
    UINT16 Data3;
    UINT8  Data4[8];
} EFI_GUID;

// ======================= Simple Text Output =======================
typedef struct {
    UINTN Reset;
    UINTN OutputString;
    UINTN TestString;
    UINTN QueryMode;
    UINTN SetMode;
    UINTN SetAttribute;
    UINTN ClearScreen;
    UINTN SetCursorPosition;
    UINTN EnableCursor;
    UINTN Mode;
} SIMPLE_TEXT_OUTPUT_PROTOCOL;

// ======================= Device Path =======================
typedef struct {
    UINT8  Type;
    UINT8  SubType;
    UINT8  Length[2];
} EFI_DEVICE_PATH_PROTOCOL;

// ======================= Simple File System =======================
typedef struct {
    UINT64 Revision;
    UINTN  OpenVolume;
} EFI_SIMPLE_FILE_SYSTEM_PROTOCOL;

// ======================= File Protocol =======================
typedef struct {
    UINT64 Revision;
    UINTN  Open;
    UINTN  Close;
    UINTN  Delete;
    UINTN  Read;
    UINTN  Write;
    UINTN  GetPosition;
    UINTN  SetPosition;
    UINTN  GetInfo;
    UINTN  SetInfo;
    UINTN  Flush;
} EFI_FILE_PROTOCOL;

// ======================= File Info =======================
typedef struct {
    UINT64 Size;
    UINT64 FileSize;
    UINT64 PhysicalSize;
    UINT8  CreateTime[16];
    UINT8  LastAccessTime[16];
    UINT8  ModificationTime[16];
    UINT64 Attribute;
} EFI_FILE_INFO;

#define EFI_FILE_DIRECTORY 0x10
#define EFI_FILE_MODE_READ 0x0000000000000001ULL

// ======================= Loaded Image =======================
typedef struct {
    UINT32 Revision;
    EFI_HANDLE ParentHandle;
    void*      SystemTable;
    EFI_HANDLE DeviceHandle;
    void*      FilePath;
    void*      Reserved;
    UINT32     LoadOptionsSize;
    void*      LoadOptions;
    void*      ImageBase;
    UINT64     ImageSize;
    UINT64     ImageCodeType;
    UINT64     ImageDataType;
    UINTN      Unload;
} EFI_LOADED_IMAGE_PROTOCOL;

// ======================= Boot Services =======================
typedef struct {
    EFI_TABLE_HEADER Hdr;

    UINTN RaiseTPL;
    UINTN RestoreTPL;

    UINTN AllocatePages;
    UINTN FreePages;
    UINTN GetMemoryMap;
    UINTN AllocatePool;
    UINTN FreePool;

    UINTN CreateEvent;
    UINTN SetTimer;
    UINTN WaitForEvent;
    UINTN SignalEvent;
    UINTN CloseEvent;
    UINTN CheckEvent;

    UINTN InstallProtocolInterface;
    UINTN ReinstallProtocolInterface;
    UINTN UninstallProtocolInterface;

    UINTN HandleProtocol;
    UINTN Reserved;
    UINTN RegisterProtocolNotify;
    UINTN LocateHandle;
    UINTN LocateDevicePath;

    UINTN InstallConfigurationTable;

    UINTN LoadImage;
    UINTN StartImage;
    UINTN Exit;
    UINTN UnloadImage;
    UINTN ExitBootServices;
    UINTN GetNextMonotonicCount;
    UINTN Stall;
    UINTN SetWatchdogTimer;

    UINTN ConnectController;
    UINTN DisconnectController;

    UINTN OpenProtocol;
    UINTN CloseProtocol;
    UINTN OpenProtocolInformation;

    UINTN ProtocolsPerHandle;
    UINTN LocateHandleBuffer;
    UINTN LocateProtocol;

    UINTN InstallMultipleProtocolInterfaces;
    UINTN UninstallMultipleProtocolInterfaces;

    UINTN CalculateCrc32;

    UINTN CopyMem;
    UINTN SetMem;
    UINTN CreateEventEx;
} EFI_BOOT_SERVICES;

// ======================= System Table =======================
typedef struct {
    EFI_TABLE_HEADER Hdr;
    UINT16*          FirmwareVendor;
    UINT32           FirmwareRevision;
    UINT32           _pad0;
    EFI_HANDLE       ConsoleInHandle;
    void*            ConIn;
    EFI_HANDLE       ConsoleOutHandle;
    SIMPLE_TEXT_OUTPUT_PROTOCOL* ConOut;
    EFI_HANDLE       StandardErrorHandle;
    SIMPLE_TEXT_OUTPUT_PROTOCOL* StdErr;
    void*            RuntimeServices;
    EFI_BOOT_SERVICES* BootServices;
    UINTN            NumberOfTableEntries;
    void*            ConfigurationTable;
} EFI_SYSTEM_TABLE;

// ======================= GUID-ы =======================
static EFI_GUID GuidSimpleFS   = { 0x964E5B22, 0x6459, 0x11D2, {0x8E,0x39,0x00,0xA0,0xC9,0x69,0x72,0x3B} };
static EFI_GUID GuidFileInfo   = { 0x09576E92, 0x6D3F, 0x11D2, {0x8E,0x39,0x00,0xA0,0xC9,0x69,0x72,0x3B} };
static EFI_GUID GuidLoadedImage= { 0x5B1B31A1, 0x9562, 0x11D2, {0x8E,0x3F,0x00,0xA0,0xC9,0x69,0x72,0x3B} };

#define AllHandles        0
#define ByProtocol        2

// ======================= Выбор варианта =======================
// #define USE_MANUAL_PE_LOADER    // Вариант 1: ручной PE-загрузчик (полный контроль)
// #define USE_ALLOC_MAX_ADDRESS   // Вариант 2: LoadImage + AllocateMaxAddress

// По умолчанию используем вариант 1
#ifndef USE_MANUAL_PE_LOADER
#define USE_MANUAL_PE_LOADER
#endif

// ======================= I/O порты =======================
static inline UINT8 inb(UINT16 port) {
    UINT8 v;
    __asm__ __volatile__("inb %1, %0" : "=a"(v) : "Nd"(port));
    return v;
}
static inline void outb(UINT16 port, UINT8 v) {
    __asm__ __volatile__("outb %0, %1" : : "a"(v), "Nd"(port));
}

// ======================= Serial =======================
static void serial_puts(const char* s) {
    while (*s) {
        while ((inb(0x3FD) & 0x20) == 0) {}
        outb(0x3F8, (UINT8)*s++);
    }
}
static void serial_puthex64(UINT64 v) {
    char b[19];
    b[0] = '0'; b[1] = 'x';
    for (int i = 0; i < 16; i++) {
        int d = (int)((v >> ((15 - i) * 4)) & 0xF);
        b[2 + i] = (char)((d < 10) ? '0' + d : 'a' + d - 10);
    }
    b[18] = 0;
    serial_puts(b);
}

// ======================= ConOut helper =======================
static SIMPLE_TEXT_OUTPUT_PROTOCOL* gConOut;

static void con_puts(const UINT16* s) {
    typedef EFI_STATUS (*OUT)(SIMPLE_TEXT_OUTPUT_PROTOCOL*, UINT16*);
    ((OUT)gConOut->OutputString)(gConOut, (UINT16*)s);
}

// ======================= Типы указателей на функции =======================
typedef EFI_STATUS (*tLocateHandleBuffer)(int, EFI_GUID*, void*, UINTN*, EFI_HANDLE**);
typedef EFI_STATUS (*tHandleProtocol)(EFI_HANDLE, EFI_GUID*, void**);
typedef EFI_STATUS (*tFreePool)(void*);
typedef EFI_STATUS (*tOpenVolume)(EFI_SIMPLE_FILE_SYSTEM_PROTOCOL*, EFI_FILE_PROTOCOL**);
typedef EFI_STATUS (*tFileOpen)(EFI_FILE_PROTOCOL*, EFI_FILE_PROTOCOL**, UINT16*, UINT64, UINT64);
typedef EFI_STATUS (*tFileClose)(EFI_FILE_PROTOCOL*);
typedef EFI_STATUS (*tFileRead)(EFI_FILE_PROTOCOL*, UINTN*, void*);
typedef EFI_STATUS (*tFileGetInfo)(EFI_FILE_PROTOCOL*, EFI_GUID*, UINTN*, void*);
typedef EFI_STATUS (*tLoadImage)(int, EFI_HANDLE, void*, void*, UINTN, EFI_HANDLE*);
typedef EFI_STATUS (*tStartImage)(EFI_HANDLE, UINTN*, UINT16**);
typedef EFI_STATUS (*tAllocatePool)(int, UINTN, void**);
typedef EFI_STATUS (*tAllocatePages)(int, int, UINTN, EFI_PHYSICAL_ADDRESS*);
typedef EFI_STATUS (*tFreePages)(EFI_PHYSICAL_ADDRESS, UINTN);
typedef EFI_STATUS (*tUnloadImage)(EFI_HANDLE);

// ======================= PE структуры (для варианта 1) =======================
#define EFI_IMAGE_DOS_SIGNATURE     0x5A4D
#define EFI_IMAGE_NT_SIGNATURE      0x00004550
#define EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC 0x20B
#define EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC 5
#define EFI_IMAGE_REL_BASED_DIR64   10
#define EFI_IMAGE_REL_BASED_ABSOLUTE 0

typedef struct {
    UINT16 e_magic;
    UINT8  _pad[58];
    UINT32 e_lfanew;
} EFI_IMAGE_DOS_HEADER;

typedef struct {
    UINT16 Machine;
    UINT16 NumberOfSections;
    UINT32 TimeDateStamp;
    UINT32 PointerToSymbolTable;
    UINT32 NumberOfSymbols;
    UINT16 SizeOfOptionalHeader;
    UINT16 Characteristics;
} EFI_IMAGE_FILE_HEADER;

typedef struct {
    UINT32 VirtualAddress;
    UINT32 Size;
} EFI_IMAGE_DATA_DIRECTORY;

typedef struct {
    UINT16 Magic;
    UINT8  MajorLinkerVersion;
    UINT8  MinorLinkerVersion;
    UINT32 SizeOfCode;
    UINT32 SizeOfInitializedData;
    UINT32 SizeOfUninitializedData;
    UINT32 AddressOfEntryPoint;
    UINT32 BaseOfCode;
    UINT64 ImageBase;
    UINT32 SectionAlignment;
    UINT32 FileAlignment;
    UINT16 MajorOperatingSystemVersion;
    UINT16 MinorOperatingSystemVersion;
    UINT16 MajorImageVersion;
    UINT16 MinorImageVersion;
    UINT16 MajorSubsystemVersion;
    UINT16 MinorSubsystemVersion;
    UINT32 Win32VersionValue;
    UINT32 SizeOfImage;
    UINT32 SizeOfHeaders;
    UINT32 CheckSum;
    UINT16 Subsystem;
    UINT16 DllCharacteristics;
    UINT64 SizeOfStackReserve;
    UINT64 SizeOfStackCommit;
    UINT64 SizeOfHeapReserve;
    UINT64 SizeOfHeapCommit;
    UINT32 LoaderFlags;
    UINT32 NumberOfRvaAndSizes;
    EFI_IMAGE_DATA_DIRECTORY DataDirectory[16];
} EFI_IMAGE_OPTIONAL_HEADER64;

typedef struct {
    UINT8  Name[8];
    UINT32 VirtualSize;
    UINT32 VirtualAddress;
    UINT32 SizeOfRawData;
    UINT32 PointerToRawData;
    UINT32 PointerToRelocations;
    UINT32 PointerToLinenumbers;
    UINT16 NumberOfRelocations;
    UINT16 NumberOfLinenumbers;
    UINT32 Characteristics;
} EFI_IMAGE_SECTION_HEADER;

typedef struct {
    UINT32 VirtualAddress;
    UINT32 SizeOfBlock;
} EFI_IMAGE_BASE_RELOCATION;

// ======================= Вспомогательные функции для варианта 1 =======================
static void* my_memcpy(void* dst, const void* src, UINTN n) {
    UINT8* d = (UINT8*)dst;
    const UINT8* s = (const UINT8*)src;
    while (n--) *d++ = *s++;
    return dst;
}

static void* my_memset(void* dst, int c, UINTN n) {
    UINT8* d = (UINT8*)dst;
    while (n--) *d++ = (UINT8)c;
    return dst;
}

// Применение релокаций PE
static EFI_STATUS apply_relocations(UINT8* imageBase, UINT64 preferredBase,
                                     EFI_IMAGE_OPTIONAL_HEADER64* opt,
                                     UINT8* relocDir, UINT32 relocSize)
{
    if (relocSize == 0 || relocDir == 0) {
        // Нет релокаций — если ImageBase не совпадает, это ошибка
        if (preferredBase != (UINT64)(UINTN)imageBase) {
            serial_puts("[!] No relocations but base differs\r\n");
            return EFI_LOAD_ERROR;
        }
        return EFI_SUCCESS;
    }

    INT64 delta = (INT64)(UINTN)imageBase - (INT64)preferredBase;
    if (delta == 0) return EFI_SUCCESS;

    UINT8* relocEnd = relocDir + relocSize;
    UINT8* p = relocDir;

    while (p < relocEnd) {
        EFI_IMAGE_BASE_RELOCATION* block = (EFI_IMAGE_BASE_RELOCATION*)p;
        if (block->SizeOfBlock == 0) break;

        UINT32 entryCount = (block->SizeOfBlock - sizeof(EFI_IMAGE_BASE_RELOCATION)) / sizeof(UINT16);
        UINT16* entries = (UINT16*)(p + sizeof(EFI_IMAGE_BASE_RELOCATION));

        for (UINT32 i = 0; i < entryCount; i++) {
            UINT16 entry = entries[i];
            UINT8 type = (UINT8)(entry >> 12);
            UINT16 offset = entry & 0x0FFF;

            if (type == EFI_IMAGE_REL_BASED_ABSOLUTE) continue;
            if (type != EFI_IMAGE_REL_BASED_DIR64) {
                serial_puts("[!] Unsupported relocation type: ");
                serial_puthex64(type);
                serial_puts("\r\n");
                return EFI_LOAD_ERROR;
            }

            UINT64* fixup = (UINT64*)(imageBase + block->VirtualAddress + offset);
            *fixup += (UINT64)delta;
        }

        p += block->SizeOfBlock;
    }

    return EFI_SUCCESS;
}

// ======================= Вариант 1: ручной PE-загрузчик =======================
#ifdef USE_MANUAL_PE_LOADER

#endif // USE_MANUAL_PE_LOADER

// ======================= Вариант 2: LoadImage с AllocateMaxAddress =======================
#ifdef USE_ALLOC_MAX_ADDRESS

static EFI_STATUS load_with_max_address(EFI_BOOT_SERVICES* bs,
                                         EFI_HANDLE imageHandle,
                                         void* fileBuf, UINTN fileSize,
                                         EFI_PHYSICAL_ADDRESS maxAddress,
                                         EFI_HANDLE* outKernelImage)
{
    tAllocatePool  AllocatePool  = (tAllocatePool)bs->AllocatePool;
    tFreePool      FreePool      = (tFreePool)bs->FreePool;
    tAllocatePages AllocatePages = (tAllocatePages)bs->AllocatePages;
    tLoadImage     LoadImage     = (tLoadImage)bs->LoadImage;
    tUnloadImage   UnloadImage   = (tUnloadImage)bs->UnloadImage;

    // Сначала выделяем буфер для копии файла ниже maxAddress
    UINTN pages = (fileSize + 0xFFF) / 0x1000;
    EFI_PHYSICAL_ADDRESS stagingAddr = maxAddress;

    EFI_STATUS st = AllocatePages(1 /* AllocateMaxAddress */, 2 /* EfiLoaderData */,
                                   pages, &stagingAddr);
    if (st != EFI_SUCCESS) {
        serial_puts("[!] Staging AllocatePages failed, status=");
        serial_puthex64(st);
        serial_puts("\r\n");
        return st;
    }

    serial_puts("[+] Staging buffer at ");
    serial_puthex64(stagingAddr);
    serial_puts(" (below ");
    serial_puthex64(maxAddress);
    serial_puts(")\r\n");

    // Копируем файл в staging буфер
    my_memcpy((void*)(UINTN)stagingAddr, fileBuf, fileSize);

    // Пустой DevicePath
    static UINT8 empty_device_path[4] = { 0x7F, 0xFF, 0x04, 0x00 };

    EFI_HANDLE kernelImage = 0;
    st = LoadImage(0, imageHandle, (void*)empty_device_path,
                   (void*)(UINTN)stagingAddr, fileSize, &kernelImage);

    // Освобождаем staging буфер после LoadImage (прошивка скопировала образ)
    // Примечание: некоторые прошивки могут использовать SourceBuffer после
    // возврата из LoadImage, но по спецификации это не гарантируется.
    // Для безопасности лучше не освобождать до StartImage, но здесь
    // освобождаем для демонстрации.

    if (st != EFI_SUCCESS || !kernelImage) {
        serial_puts("[!] LoadImage failed, status=");
        serial_puthex64(st);
        serial_puts("\r\n");
        tFreePages FreePages = (tFreePages)bs->FreePages;
        FreePages(stagingAddr, pages);
        return st;
    }

    serial_puts("[+] LoadImage OK, image handle=");
    serial_puthex64((UINT64)(UINTN)kernelImage);
    serial_puts("\r\n");

    // Проверяем ImageBase через LoadedImageProtocol
    tHandleProtocol HandleProtocol = (tHandleProtocol)bs->HandleProtocol;
    EFI_LOADED_IMAGE_PROTOCOL* loadedImage = 0;
    st = HandleProtocol(kernelImage, &GuidLoadedImage, (void**)&loadedImage);
    if (st == EFI_SUCCESS && loadedImage) {
        serial_puts("[dbg] Loaded ImageBase = ");
        serial_puthex64((UINT64)(UINTN)loadedImage->ImageBase);
        serial_puts("\r\n");

        if ((UINT64)(UINTN)loadedImage->ImageBase >= maxAddress) {
            serial_puts("[!] WARN: ImageBase is above requested max address!\r\n");
            serial_puts("[!] Firmware ignored our preference. Unloading...\r\n");
            UnloadImage(kernelImage);
            // Освобождаем staging
            tFreePages FreePages2 = (tFreePages)bs->FreePages;
            FreePages2(stagingAddr, pages);
            return EFI_LOAD_ERROR;
        }
    }

    *outKernelImage = kernelImage;

    // Освобождаем staging (образ скопирован прошивкой)
    tFreePages FreePages3 = (tFreePages)bs->FreePages;
    FreePages3(stagingAddr, pages);

    return EFI_SUCCESS;
}

#endif // USE_ALLOC_MAX_ADDRESS

#ifdef USE_MANUAL_PE_LOADER
static EFI_STATUS manual_load_and_start_pe_with_systable(
    EFI_BOOT_SERVICES* bs,
    void* fileBuf, UINTN fileSize,
    EFI_PHYSICAL_ADDRESS maxAddress,
    EFI_SYSTEM_TABLE* SystemTable);
#endif

// ======================= Основная функция загрузки =======================
static EFI_STATUS load_and_start_kernel(EFI_BOOT_SERVICES* bs, EFI_HANDLE imageHandle,
                                         EFI_SYSTEM_TABLE* SystemTable)
{
    tLocateHandleBuffer LocateHandleBuffer = (tLocateHandleBuffer)bs->LocateHandleBuffer;
    tHandleProtocol     HandleProtocol     = (tHandleProtocol)bs->HandleProtocol;
    tFreePool           FreePool           = (tFreePool)bs->FreePool;
    tStartImage         StartImage         = (tStartImage)bs->StartImage;

    EFI_HANDLE* handles = 0;
    UINTN count = 0;

    EFI_STATUS st = LocateHandleBuffer(ByProtocol, &GuidSimpleFS, 0, &count, &handles);
    if (st != EFI_SUCCESS || count == 0) {
        serial_puts("[!] No SimpleFS handles, status=");
        serial_puthex64(st);
        serial_puts("\r\n");
        con_puts((UINT16[]){ 'N','o',' ','F','S','\r','\n', 0 });
        return st;
    }

    static UINT16 kernelName[] = {
        '\\','k','e','r','n','e','l','.','e','f','i', 0
    };

    for (UINTN i = 0; i < count; i++) {
        EFI_SIMPLE_FILE_SYSTEM_PROTOCOL* sfs = 0;
        if (HandleProtocol(handles[i], &GuidSimpleFS, (void**)&sfs) != EFI_SUCCESS || !sfs)
            continue;

        tOpenVolume OpenVolume = (tOpenVolume)sfs->OpenVolume;
        EFI_FILE_PROTOCOL* root = 0;
        if (OpenVolume(sfs, &root) != EFI_SUCCESS || !root)
            continue;

        tFileOpen FileOpen = (tFileOpen)root->Open;

        EFI_FILE_PROTOCOL* kernelFile = 0;
        st = FileOpen(root, &kernelFile, kernelName, EFI_FILE_MODE_READ, 0);
        if (st != EFI_SUCCESS || !kernelFile) {
            ((tFileClose)root->Close)(root);
            continue;
        }

        serial_puts("[+] kernel.efi found on handle ");
        serial_puthex64((UINT64)(UINTN)handles[i]);
        serial_puts("\r\n");

        // Читаем файл целиком
        tFileGetInfo FileGetInfo = (tFileGetInfo)kernelFile->GetInfo;
        tFileRead    FileRead    = (tFileRead)kernelFile->Read;
        tAllocatePool AllocatePool = (tAllocatePool)bs->AllocatePool;

        UINT8 infoBuf[256];
        UINTN infoSize = sizeof(infoBuf);
        st = FileGetInfo(kernelFile, &GuidFileInfo, &infoSize, infoBuf);
        if (st != EFI_SUCCESS) {
            serial_puts("[!] GetInfo failed\r\n");
            ((tFileClose)kernelFile->Close)(kernelFile);
            ((tFileClose)root->Close)(root);
            FreePool(handles);
            return st;
        }

        EFI_FILE_INFO* fi = (EFI_FILE_INFO*)infoBuf;
        UINTN fileSize = (UINTN)fi->FileSize;

        void* fileBuf = 0;
        st = AllocatePool(2 /* EfiLoaderData */, fileSize, &fileBuf);
        if (st != EFI_SUCCESS || !fileBuf) {
            serial_puts("[!] AllocatePool failed\r\n");
            ((tFileClose)kernelFile->Close)(kernelFile);
            ((tFileClose)root->Close)(root);
            FreePool(handles);
            return st;
        }

        UINTN readSize = fileSize;
        st = FileRead(kernelFile, &readSize, fileBuf);
        ((tFileClose)kernelFile->Close)(kernelFile);
        ((tFileClose)root->Close)(root);

        if (st != EFI_SUCCESS || readSize != fileSize) {
            serial_puts("[!] Read failed\r\n");
            FreePool(fileBuf);
            FreePool(handles);
            return st;
        }

        serial_puts("[+] kernel.efi loaded: ");
        serial_puthex64(fileSize);
        serial_puts(" bytes at ");
        serial_puthex64((UINT64)(UINTN)fileBuf);
        serial_puts("\r\n");

        // Ограничение: 2 ГБ (0x80000000)
        EFI_PHYSICAL_ADDRESS maxAddr = 0x80000000ULL;

        EFI_HANDLE kernelImage = 0;

#ifdef USE_MANUAL_PE_LOADER
        serial_puts("[+] Using MANUAL PE LOADER (variant 1)\r\n");
        // Для ручного загрузчика нужно передать SystemTable
        // Модифицируем manual_load_and_start_pe чтобы принимать SystemTable
        // (см. ниже упрощённый вызов)
        st = manual_load_and_start_pe_with_systable(bs, fileBuf, fileSize, maxAddr, SystemTable);
        FreePool(fileBuf);
        FreePool(handles);
        return st;
#elif defined(USE_ALLOC_MAX_ADDRESS)
        serial_puts("[+] Using LOADIMAGE with MAX ADDRESS (variant 2)\r\n");
        st = load_with_max_address(bs, imageHandle, fileBuf, fileSize, maxAddr, &kernelImage);
        FreePool(fileBuf);
        if (st != EFI_SUCCESS) {
            FreePool(handles);
            return st;
        }

        con_puts((UINT16[]){ 'S','t','a','r','t','i','n','g',' ','k','e','r','n','e','l','.','.','.','\r','\n', 0 });
        serial_puts("[+] Starting kernel.efi ...\r\n");

        UINTN exitDataSize = 0;
        UINT16* exitData = 0;
        st = StartImage(kernelImage, &exitDataSize, &exitData);
        serial_puts("[!] kernel returned, status=");
        serial_puthex64(st);
        serial_puts("\r\n");
        FreePool(handles);
        return st;
#else
        serial_puts("[!] No loader variant selected\r\n");
        FreePool(fileBuf);
        FreePool(handles);
        return EFI_LOAD_ERROR;
#endif
    }

    serial_puts("[!] kernel.efi not found on any FS\r\n");
    con_puts((UINT16[]){ 'k','e','r','n','e','l','.','e','f','i',' ','n','o','t',' ','f','o','u','n','d','\r','\n', 0 });
    FreePool(handles);
    return EFI_NOT_FOUND;
}

// ======================= Модифицированный manual_load_and_start_pe с SystemTable =======================
#ifdef USE_MANUAL_PE_LOADER
static EFI_STATUS manual_load_and_start_pe_with_systable(EFI_BOOT_SERVICES* bs,
                                                          void* fileBuf, UINTN fileSize,
                                                          EFI_PHYSICAL_ADDRESS maxAddress,
                                                          EFI_SYSTEM_TABLE* SystemTable)
{
    tAllocatePages AllocatePages = (tAllocatePages)bs->AllocatePages;
    tFreePages     FreePages     = (tFreePages)bs->FreePages;

    UINT8* raw = (UINT8*)fileBuf;

    if (fileSize < sizeof(EFI_IMAGE_DOS_HEADER)) {
        serial_puts("[!] File too small for DOS header\r\n");
        return EFI_LOAD_ERROR;
    }

    EFI_IMAGE_DOS_HEADER* dos = (EFI_IMAGE_DOS_HEADER*)raw;
    if (dos->e_magic != EFI_IMAGE_DOS_SIGNATURE) {
        serial_puts("[!] Invalid DOS signature\r\n");
        return EFI_LOAD_ERROR;
    }

    if (dos->e_lfanew + 4 + sizeof(EFI_IMAGE_FILE_HEADER) > fileSize) {
        serial_puts("[!] e_lfanew out of bounds\r\n");
        return EFI_LOAD_ERROR;
    }

    UINT32 ntSig = *(UINT32*)(raw + dos->e_lfanew);
    if (ntSig != EFI_IMAGE_NT_SIGNATURE) {
        serial_puts("[!] Invalid NT signature\r\n");
        return EFI_LOAD_ERROR;
    }

    EFI_IMAGE_FILE_HEADER* fileHdr = (EFI_IMAGE_FILE_HEADER*)(raw + dos->e_lfanew + 4);
    EFI_IMAGE_OPTIONAL_HEADER64* optHdr =
        (EFI_IMAGE_OPTIONAL_HEADER64*)(raw + dos->e_lfanew + 4 + sizeof(EFI_IMAGE_FILE_HEADER));

    if (optHdr->Magic != EFI_IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
        serial_puts("[!] Not a PE32+ image\r\n");
        return EFI_LOAD_ERROR;
    }

    serial_puts("[dbg] PE32+ SizeOfImage=");
    serial_puthex64(optHdr->SizeOfImage);
    serial_puts(" EntryRVA=");
    serial_puthex64(optHdr->AddressOfEntryPoint);
    serial_puts("\r\n");

    UINTN imagePages = (optHdr->SizeOfImage + 0xFFF) / 0x1000;
    EFI_PHYSICAL_ADDRESS imageBase = maxAddress;

    EFI_STATUS st = AllocatePages(1, 2, imagePages, &imageBase);
    if (st != EFI_SUCCESS) {
        serial_puts("[!] AllocatePages for image failed, status=");
        serial_puthex64(st);
        serial_puts("\r\n");
        return st;
    }

    serial_puts("[+] Image allocated at ");
    serial_puthex64(imageBase);
    serial_puts(" (below ");
    serial_puthex64(maxAddress);
    serial_puts(")\r\n");

    my_memset((void*)(UINTN)imageBase, 0, optHdr->SizeOfImage);

    UINT32 headersSize = optHdr->SizeOfHeaders;
    if (headersSize > fileSize) headersSize = (UINT32)fileSize;
    my_memcpy((void*)(UINTN)imageBase, raw, headersSize);

    EFI_IMAGE_SECTION_HEADER* sections =
        (EFI_IMAGE_SECTION_HEADER*)((UINT8*)optHdr + fileHdr->SizeOfOptionalHeader);

    for (UINT16 i = 0; i < fileHdr->NumberOfSections; i++) {
        EFI_IMAGE_SECTION_HEADER* sec = &sections[i];

        if (sec->SizeOfRawData == 0) continue;
        if (sec->PointerToRawData + sec->SizeOfRawData > fileSize) {
            serial_puts("[!] Section data out of file bounds\r\n");
            FreePages(imageBase, imagePages);
            return EFI_LOAD_ERROR;
        }

        UINT32 destOffset = sec->VirtualAddress;
        UINT32 copySize = sec->SizeOfRawData;
        if (destOffset + copySize > optHdr->SizeOfImage) {
            serial_puts("[!] Section exceeds SizeOfImage\r\n");
            FreePages(imageBase, imagePages);
            return EFI_LOAD_ERROR;
        }

        my_memcpy((void*)(UINTN)(imageBase + destOffset),
                  raw + sec->PointerToRawData,
                  copySize);

        serial_puts("[dbg] Section ");
        for (int j = 0; j < 8; j++) {
            char c = (char)sec->Name[j];
            if (c == 0) break;
            char buf[2] = {c, 0};
            serial_puts(buf);
        }
        serial_puts(" -> ");
        serial_puthex64(imageBase + destOffset);
        serial_puts(" size=");
        serial_puthex64(copySize);
        serial_puts("\r\n");
    }

    UINT32 relocRVA = optHdr->DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC].VirtualAddress;
    UINT32 relocSize = optHdr->DataDirectory[EFI_IMAGE_DIRECTORY_ENTRY_BASERELOC].Size;

    if (relocRVA != 0 && relocSize != 0) {
        if (relocRVA + relocSize > optHdr->SizeOfImage) {
            serial_puts("[!] Reloc directory out of image bounds\r\n");
            FreePages(imageBase, imagePages);
            return EFI_LOAD_ERROR;
        }
        st = apply_relocations((UINT8*)(UINTN)imageBase, optHdr->ImageBase,
                               optHdr, (UINT8*)(UINTN)(imageBase + relocRVA), relocSize);
        if (st != EFI_SUCCESS) {
            FreePages(imageBase, imagePages);
            return st;
        }
        serial_puts("[+] Relocations applied\r\n");
    } else {
        serial_puts("[dbg] No relocations\r\n");
        if ((UINT64)imageBase != optHdr->ImageBase) {
            serial_puts("[!] No relocs but base differs\r\n");
            FreePages(imageBase, imagePages);
            return EFI_LOAD_ERROR;
        }
    }

    UINT64 entryPoint = imageBase + optHdr->AddressOfEntryPoint;
    serial_puts("[+] Entry point at ");
    serial_puthex64(entryPoint);
    serial_puts("\r\n");

    typedef EFI_STATUS (*PE_ENTRY)(EFI_HANDLE, EFI_SYSTEM_TABLE*);
    PE_ENTRY entry = (PE_ENTRY)(UINTN)entryPoint;

    serial_puts("[+] Calling PE entry point...\r\n");
    st = entry(0, SystemTable);

    serial_puts("[!] PE entry returned, status=");
    serial_puthex64(st);
    serial_puts("\r\n");

    FreePages(imageBase, imagePages);
    return st;
}
#endif

// ======================= Точка входа =======================
EFI_STATUS efi_main(EFI_HANDLE ImageHandle, EFI_SYSTEM_TABLE* SystemTable)
{
    gConOut = SystemTable->ConOut;

    static UINT16 banner[] = {
        'B','O','O','T','X','6','4',':',' ','l','o','a','d','e','r','\r','\n', 0
    };
    con_puts(banner);
    serial_puts("BOOTX64: loader started\r\n");

    EFI_BOOT_SERVICES* bs = SystemTable->BootServices;
    if (!bs) {
        serial_puts("[!] BootServices == NULL\r\n");
        for (;;) __asm__ __volatile__("hlt");
    }

    EFI_STATUS st = load_and_start_kernel(bs, ImageHandle, SystemTable);

    serial_puts("[!] loader done, status=");
    serial_puthex64(st);
    serial_puts("\r\n");

    con_puts((UINT16[]){ 'L','o','a','d','e','r',' ','h','a','l','t','e','d','.','\r','\n', 0 });

    for (;;) {
        __asm__ __volatile__("hlt");
    }

    return EFI_SUCCESS;
}