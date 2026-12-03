#ifndef AEOS_TYPES_H
#define AEOS_TYPES_H

typedef unsigned char      u8;
typedef unsigned short     u16;
typedef unsigned int       u32;
typedef unsigned long long u64;

typedef signed char        i8;
typedef signed short       i16;
typedef signed int         i32;
typedef signed long long   i64;

/* Целочисленный тип, достаточный для хранения указателя (x86-64) */
typedef unsigned long long uptr;
typedef signed   long long iptr;

#ifndef NULL
#define NULL ((void*)0)
#endif

#endif
