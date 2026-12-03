#ifndef BOOT_INFO_H
#define BOOT_INFO_H

/* Freestanding-проект: не тянем системные заголовки.
   Все типы определяем сами, согласованно между модулями. */

typedef unsigned char      UINT8;
typedef unsigned short     UINT16;
typedef unsigned int       UINT32;
typedef unsigned long long UINT64;
typedef unsigned long long UINTN;

typedef signed char        INT8;
typedef signed short       INT16;
typedef signed int         INT32;
typedef signed long long   INT64;

typedef UINT8  uint8_t;
typedef UINT16 uint16_t;
typedef UINT32 uint32_t;
typedef UINT64 uint64_t;

typedef INT8   int8_t;
typedef INT16  int16_t;
typedef INT32  int32_t;
typedef INT64  int64_t;

/* Сокращённые алиасы для драйверов */
typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;
typedef unsigned long long uptr;

typedef signed char        i8;
typedef signed short       i16;
typedef signed int         i32;
typedef signed long long   i64;

/* size_t — согласован с MinGW-w64 (unsigned long long) */
typedef unsigned long long size_t;

#ifndef NULL
#define NULL ((void*)0)
#endif

/* Логические типы */
typedef int                bool;
#define true  1
#define false 0

#endif // BOOT_INFO_H