// iommu.h — Обнаружение и инициализация IOMMU (Intel VT-d / AMD-Vi)
#ifndef IOMMU_H
#define IOMMU_H

#include "boot_info.h"

typedef enum {
    IOMMU_TYPE_NONE = 0,
    IOMMU_TYPE_INTEL_VTD,
    IOMMU_TYPE_AMD_VI
} iommu_type_t;

// Поиск таблиц DMAR / IVRS и инициализация аппаратных блоков IOMMU
int iommu_init(u64 dmar_phys, u64 ivrs_phys);

// Получить обнаруженный тип IOMMU
iommu_type_t iommu_get_type(void);

// Печать статуса и состояния регистров IOMMU в UART
void iommu_dump(void);

// Проверить и вывести ошибки DMA (Fault Status) в UART
void iommu_poll_faults(void);

#endif // IOMMU_H