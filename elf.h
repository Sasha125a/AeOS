// elf.h — Загрузчик простых ELF64-файлов (Ring 3)
#ifndef ELF_H
#define ELF_H

#include "boot_info.h"
#include "ahci.h"
#include "usermode.h"   // для usermode_ctx_t

/* ---------- ELF64 типы ---------- */
typedef u64 Elf64_Addr;
typedef u64 Elf64_Off;
typedef u16 Elf64_Half;
typedef u32 Elf64_Word;
typedef u32 Elf64_Sword;
typedef u64 Elf64_Xword;
typedef u64 Elf64_Sxword;

#define EI_NIDENT 16
#define EI_MAG0    0
#define EI_MAG1    1
#define EI_MAG2    2
#define EI_MAG3    3
#define EI_CLASS   4
#define EI_DATA    5
#define EI_VERSION 6
#define EI_OSABI   7

#define ELFMAG0 0x7F
#define ELFMAG1 'E'
#define ELFMAG2 'L'
#define ELFMAG3 'F'

#define ELFCLASS64  2
#define ELFDATA2LSB 1
#define EV_CURRENT  1
#define ELFOSABI_SYSV  0
#define ELFOSABI_LINUX 3

/* Типы файлов */
#define ET_NONE 0
#define ET_REL  1
#define ET_EXEC 2
#define ET_DYN  3
#define ET_CORE 4

/* Машины */
#define EM_X86_64 62

typedef struct {
    u8  e_ident[EI_NIDENT];
    u16 e_type;
    u16 e_machine;
    u32 e_version;
    u64 e_entry;
    u64 e_phoff;
    u64 e_shoff;
    u32 e_flags;
    u16 e_ehsize;
    u16 e_phentsize;
    u16 e_phnum;
    u16 e_shentsize;
    u16 e_shnum;
    u16 e_shstrndx;
} __attribute__((packed)) Elf64_Ehdr;

#define PT_NULL    0
#define PT_LOAD    1
#define PT_DYNAMIC 2
#define PT_INTERP  3
#define PT_NOTE    4
#define PT_SHLIB   5
#define PT_PHDR    6
#define PT_TLS     7

#define PF_X 1
#define PF_W 2
#define PF_R 4

typedef struct {
    u32 p_type;
    u32 p_flags;
    u64 p_offset;
    u64 p_vaddr;
    u64 p_paddr;
    u64 p_filesz;
    u64 p_memsz;
    u64 p_align;
} __attribute__((packed)) Elf64_Phdr;

/* ---------- Коды ошибок ---------- */
#define ELF_OK            0
#define ELF_ERR_GENERIC  (-1)
#define ELF_ERR_READ     (-2)
#define ELF_ERR_MAGIC    (-3)
#define ELF_ERR_CLASS    (-4)
#define ELF_ERR_MACHINE  (-5)
#define ELF_ERR_TYPE     (-6)
#define ELF_ERR_NOPHDR   (-7)
#define ELF_ERR_NOMEM    (-8)
#define ELF_ERR_PHNUM    (-9)

/* ---------- Публичное API ---------- */

/* Загрузить ELF с диска и запустить в Ring 3. */
int elf_exec(const char* name);

/* Загрузить ELF из буфера и запустить в Ring 3. */
long elf_load_buffer(const u8* data, u64 size, u64* out_entry);

/* Загрузить ELF в userspace, но НЕ запускать.
   Создаёт изолированное адресное пространство (CR3).
   Заполняет out_ctx (entry, user_stack, arg) и out_cr3.
   Дополнительно возвращает физический базовый адрес и число страниц
   для сегментов ELF и для стека пользователя. */
int elf_load_user(const u8* data, u64 size, const char* name,
                  usermode_ctx_t* out_ctx, u64* out_cr3,
                  u64* out_code_phys, u64* out_code_pages,
                  u64* out_stack_phys, u64* out_stack_pages);

/* Освободить ресурсы пользовательского процесса:
   физические страницы сегментов ELF, стек пользователя и таблицы страниц. */
void elf_free_user_process(u64 cr3, u64 code_phys, u64 code_pages,
                           u64 stack_phys, u64 stack_pages);

/* Совместимость с прежним именем */
int elf_exec_user(const char* name);

#endif /* ELF_H */