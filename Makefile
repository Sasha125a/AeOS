WINECC   ?= x86_64-w64-mingw32-gcc
TARGET    = BOOTX64.EFI
SRC       = main.c
IMG       = hdd.img
IMG2      = hdd2.img
IMG_SIZE  = 16M
HDD_SIZE_MB = 100
HDD_ROOT = hdd_root
HDD_ROOT2 = hdd2_root
ISO_ROOT = iso_root

USER_INCS   = include/types.h include/syscall.h include/font8x8.h include/ae_win.h include/ae_str.h include/ae_gfx.h include/ae_mem.h
USER_CFLAGS = -c -ffreestanding -fno-stack-protector -fno-pic -mno-red-zone \
              -fno-asynchronous-unwind-tables -Wa,-mx86-used-note=no -Iinclude

# Структура ESP (EFI System Partition)
ESP_DIR   = esp
BOOT_DIR  = $(ESP_DIR)/EFI/BOOT

all: $(IMG) $(IMG2) kernel2.iso
	@if [ -d .git ]; then \
		git add -A && \
		(git diff --cached --quiet || git commit -m "build $(shell date '+%Y-%m-%d %H:%M:%S')") >/dev/null && \
		echo "✓ Автоснимок исходников сохранён в Git"; \
	fi

$(TARGET): $(SRC)
	$(WINECC) -ffreestanding -fno-stack-protector -mno-red-zone -nostdlib -O2 -Wall \
		-mno-stack-arg-probe \
		-Wl,--subsystem,10 -Wl,-e,efi_main \
		-o $(TARGET) $(SRC)

kernel.efi: kernel.c interrupts.c keyboard.c uart.c graphics.c paging.c ahci.c pmm.c qca9377.c log_autosave.c iommu.c acpi.c sched.c fat32.c kthread_test.c klog_win.c vfs.c elf.c usermode.c pci.c xhci.c
	$(WINECC) -ffreestanding -fno-stack-protector -mno-red-zone -nostdlib -O2 -Wall \
		-mno-stack-arg-probe \
		-Wl,--subsystem,10 -Wl,-e,efi_main \
		-o $@ $^

except.o: except.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o except.o except.c

except.elf: except.o
	ld -nostdlib -static -T except.ld -o except.elf except.o

bg_daemon.o: bg_daemon.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o bg_daemon.o bg_daemon.c

daemon.elf: bg_daemon.o
	ld -nostdlib -static -T except.ld -o daemon.elf bg_daemon.o

usbd.o: usbd.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o usbd.o usbd.c

usbd.elf: usbd.o
	ld -nostdlib -static -T except.ld -o usbd.elf usbd.o

wm.o: wm.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o wm.o wm.c

wm.elf: wm.o
	ld -nostdlib -static -T except.ld -o wm.elf wm.o

demo.o: demo.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o demo.o demo.c

demo.elf: demo.o
	ld -nostdlib -static -T except.ld -o demo.elf demo.o

explorer.o: explorer.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o explorer.o explorer.c

explorer.elf: explorer.o
	ld -nostdlib -static -T except.ld -o explorer.elf explorer.o

terminal.o: terminal.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o terminal.o terminal.c

terminal.elf: terminal.o
	ld -nostdlib -static -T except.ld -o terminal.elf terminal.o

sapera.o: sapera.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o sapera.o sapera.c

sapera.elf: sapera.o
	ld -nostdlib -static -T except.ld -o sapera.elf sapera.o

aesdk.o: aesdk.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o aesdk.o aesdk.c

aesdk.elf: aesdk.o
	ld -nostdlib -static -T except.ld -o aesdk.elf aesdk.o

pong.o: pong.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o pong.o pong.c

pong.elf: pong.o
	ld -nostdlib -static -T except.ld -o pong.elf pong.o

snake.o: snake.c $(USER_INCS)
	gcc $(USER_CFLAGS) -o snake.o snake.c

snake.elf: snake.o
	ld -nostdlib -static -T except.ld -o snake.elf snake.o

# Создание пустого образа
hdd.img: BOOTX64.EFI kernel.efi except.elf daemon.elf usbd.elf wm.elf demo.elf explorer.elf pong.elf snake.elf terminal.elf aesdk.elf sapera.elf
	@echo "=== СОЗДАНИЕ ОБРАЗА HDD (FAT32) С ПРАВИЛЬНОЙ UEFI СТРУКТУРОЙ ==="
	@echo "Размер образа: $(HDD_SIZE_MB) MB"
	
	# Очищаем временную папку
	rm -rf $(HDD_ROOT)
	
	# Создаем правильную структуру для UEFI
	mkdir -p $(HDD_ROOT)/EFI/BOOT
	mkdir -p $(HDD_ROOT)/programs
	mkdir -p $(HDD_ROOT)/config
	mkdir -p $(HDD_ROOT)/logs
	mkdir -p $(HDD_ROOT)/include
	
	# Копируем загрузчик в правильное место
	@if [ -f BOOTX64.EFI ]; then \
		echo "  Копирование BOOTX64.EFI в EFI/BOOT/"; \
		cp BOOTX64.EFI $(HDD_ROOT)/EFI/BOOT/; \
	fi

	@if [ -f kernel.efi ]; then \
		cp kernel.efi $(HDD_ROOT); \
	fi

	@if [ -f except.elf ]; then \
		cp except.elf $(HDD_ROOT); \
	fi

	@if [ -f daemon.elf ]; then \
		cp daemon.elf $(HDD_ROOT); \
	fi

	@if [ -f usbd.elf ]; then \
		cp usbd.elf $(HDD_ROOT); \
	fi

	@if [ -f wm.elf ]; then \
		cp wm.elf $(HDD_ROOT); \
	fi

	@if [ -f demo.elf ]; then \
		cp demo.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f explorer.elf ]; then \
		cp explorer.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f terminal.elf ]; then \
		cp terminal.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f sapera.elf ]; then \
		cp sapera.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f aesdk.elf ]; then \
		cp aesdk.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f pong.elf ]; then \
		cp pong.elf $(HDD_ROOT)/programs/; \
	fi

	@if [ -f snake.elf ]; then \
		cp snake.elf $(HDD_ROOT)/programs/; \
	fi
	
	# Копируем папку include со всем содержимым в корень
	@if [ -d include ]; then \
		echo "  Копирование папки include/ в корень диска"; \
		cp -r include/. $(HDD_ROOT)/include/; \
	fi
	
	# Создаем тестовые файлы
	echo "Hello from MyOS!" > $(HDD_ROOT)/readme.txt
	echo "This is a test file on the HDD image" > $(HDD_ROOT)/test.txt
	
	# Создаем файл конфигурации
	echo "# MyOS Configuration" > $(HDD_ROOT)/config/system.cfg
	echo "version = 1.0" >> $(HDD_ROOT)/config/system.cfg
	echo "graphics = yes" >> $(HDD_ROOT)/config/system.cfg
	
	# Создаем startup.nsh для автозагрузки (если EFI не найдет загрузчик)
	echo "FS0:" > $(HDD_ROOT)/startup.nsh
	echo "EFI\\BOOT\\BOOTX64.EFI" >> $(HDD_ROOT)/startup.nsh
	
	# Создаем пустой образ
	dd if=/dev/zero of=hdd.img bs=1M count=$(HDD_SIZE_MB) status=progress
	
	# Форматируем в FAT32
	mkfs.fat -F 32 -s 1 -S 512 hdd.img
	
	# Монтируем образ для копирования
	@echo "Монтирование образа..."
	mkdir -p mnt_hdd
	sudo mount -o loop hdd.img mnt_hdd
	
	# Копируем все файлы
	@echo "Копирование файлов в образ..."
	sudo cp -r $(HDD_ROOT)/* mnt_hdd/ 2>/dev/null || true
	
	# Создаем дополнительные директории
	sudo mkdir -p mnt_hdd/programs mnt_hdd/config mnt_hdd/logs mnt_hdd/include 2>/dev/null || true
	
	# Синхронизируем и размонтируем
	sync
	sudo umount mnt_hdd
	rmdir mnt_hdd
	
	# Очищаем временную папку
	rm -rf $(HDD_ROOT)
	
	# Проверяем содержимое образа
	@echo ""
	@echo "=== СОДЕРЖИМОЕ HDD ОБРАЗА ==="
	mdir -i hdd.img ::/
	@echo ""
	mdir -i hdd.img ::/EFI/BOOT
	@echo ""
	mdir -i hdd.img ::/include
	@echo ""
	@echo "✓ HDD образ создан: hdd.img ($(HDD_SIZE_MB) MB)"
	@echo "  UEFI загрузчик: EFI/BOOT/BOOTX64.EFI"
	@echo "  Папка include скопирована в корень диска"

hdd2.img: BOOTX64.EFI kernel.efi except.elf daemon.elf usbd.elf wm.elf demo.elf explorer.elf
	@echo "=== СОЗДАНИЕ ОБРАЗА HDD (FAT32) С ПРАВИЛЬНОЙ UEFI СТРУКТУРОЙ ==="
	@echo "Размер образа: $(HDD_SIZE_MB) MB"
	
	# Очищаем временную папку
	rm -rf $(HDD_ROOT2)
	
	# Создаем правильную структуру для UEFI
	mkdir -p $(HDD_ROOT2)/EFI/BOOT
	mkdir -p $(HDD_ROOT2)/programs
	mkdir -p $(HDD_ROOT2)/config
	mkdir -p $(HDD_ROOT2)/logs
	
	# Копируем загрузчик в правильное место
	@if [ -f BOOTX64.EFI ]; then \
		echo "  Копирование BOOTX64.EFI в EFI/BOOT/"; \
		cp BOOTX64.EFI $(HDD_ROOT2)/EFI/BOOT/; \
	fi

	@if [ -f kernel.efi ]; then \
		cp kernel.efi $(HDD_ROOT2); \
	fi

	@if [ -f except.elf ]; then \
		cp except.elf $(HDD_ROOT2); \
	fi

	@if [ -f daemon.elf ]; then \
		cp daemon.elf $(HDD_ROOT2); \
	fi

	@if [ -f usbd.elf ]; then \
		cp usbd.elf $(HDD_ROOT2); \
	fi

	@if [ -f wm.elf ]; then \
		cp wm.elf $(HDD_ROOT2); \
	fi

	@if [ -f demo.elf ]; then \
		cp demo.elf $(HDD_ROOT2)/programs/; \
	fi

	@if [ -f explorer.elf ]; then \
		cp explorer.elf $(HDD_ROOT2)/programs/; \
	fi
	
	# Создаем тестовые файлы
	echo "Hello from MyOS!" > $(HDD_ROOT2)/readme.txt
	echo "This is a test file on the HDD image" > $(HDD_ROOT2)/test.txt
	
	# Создаем файл конфигурации
	echo "# MyOS Configuration" > $(HDD_ROOT2)/config/system.cfg
	echo "version = 1.0" >> $(HDD_ROOT2)/config/system.cfg
	echo "graphics = yes" >> $(HDD_ROOT2)/config/system.cfg
	
	# Создаем startup.nsh для автозагрузки (если EFI не найдет загрузчик)
	echo "FS0:" > $(HDD_ROOT2)/startup.nsh
	echo "EFI\\BOOT\\BOOTX64.EFI" >> $(HDD_ROOT2)/startup.nsh
	
	# Создаем пустой образ
	dd if=/dev/zero of=hdd2.img bs=1M count=$(HDD_SIZE_MB) status=progress
	
	# Форматируем в FAT32
	mkfs.fat -F 32 -s 1 -S 512 hdd2.img
	
	# Монтируем образ для копирования
	@echo "Монтирование образа..."
	mkdir -p mnt_hdd
	sudo mount -o loop hdd2.img mnt_hdd
	
	# Копируем все файлы
	@echo "Копирование файлов в образ..."
	sudo cp -r $(HDD_ROOT2)/* mnt_hdd/ 2>/dev/null || true
	
	# Создаем дополнительные директории
	sudo mkdir -p mnt_hdd/programs mnt_hdd/config mnt_hdd/logs 2>/dev/null || true
	
	# Синхронизируем и размонтируем
	sync
	sudo umount mnt_hdd
	rmdir mnt_hdd
	
	# Очищаем временную папку
	rm -rf $(HDD_ROOT2)
	
	# Проверяем содержимое образа
	@echo ""
	@echo "=== СОДЕРЖИМОЕ HDD ОБРАЗА ==="
	mdir -i hdd2.img ::/
	@echo ""
	mdir -i hdd2.img ::/EFI/BOOT
	@echo ""
	@echo "✓ HDD образ создан: hdd2.img ($(HDD_SIZE_MB) MB)"
	@echo "  UEFI загрузчик: EFI/BOOT/BOOTX64.EFI"

kernel2.iso: kernel.efi BOOTX64.EFI
	@echo "=== СОЗДАНИЕ ЗАГРУЗОЧНОГО ISO ==="
	rm -rf $(ISO_ROOT)
	mkdir -p $(ISO_ROOT)/EFI/BOOT
	cp BOOTX64.EFI $(ISO_ROOT)/EFI/BOOT/
	cp kernel.efi $(ISO_ROOT)/

	# Создаём FAT12-образ для EFI (1.44 МБ) с BOOTX64.EFI и kernel.efi внутри
	dd if=/dev/zero of=efi.img bs=512 count=2880 2>/dev/null
	mkfs.vfat -F 12 efi.img >/dev/null
	mmd -i efi.img ::/EFI
	mmd -i efi.img ::/EFI/BOOT
	mcopy -i efi.img BOOTX64.EFI ::/EFI/BOOT/BOOTX64.EFI
	mcopy -i efi.img kernel.efi   ::/kernel.efi

	# Создаём ISO с правильными UEFI флагами
	xorriso -as mkisofs \
		-iso-level 3 \
		-full-iso9660-filenames \
		-volid "MYOS_20260914" \
		-eltorito-alt-boot \
		-eltorito-platform efi \
		-e efi.img \
		-no-emul-boot \
		-boot-load-size 4 \
		-output kernel2.iso \
		iso_root \
		efi.img

	rm -rf $(ISO_ROOT) efi.img
	@echo "✓ ISO образ создан: kernel2.iso"

run: $(IMG) $(IMG2)
	qemu-system-x86_64 \
		-bios /usr/share/ovmf/OVMF.fd \
		-m 1G \
		-smp 4 \
		-M q35 \
		-device ahci,id=ahci0 \
		-drive if=none,file=hdd.img,format=raw,id=disk1 \
		-device ide-hd,drive=disk1,bus=ahci0.0 \
		-serial file:serial.log \
		-device nec-usb-xhci,id=xhci,msi=off,msix=on \
		-device usb-mouse,bus=xhci.0 \
		-d int -D qemu.log

clean:
	rm -f $(TARGET) $(IMG) serial.log kernel.efi hello.elf hello.o explorer.elf explorer.o daemon.elf daemon.o usbd.elf usbd.o wm.elf wm.o demo.elf demo.o
	rm -rf $(ESP_DIR)

.PHONY: all run run-gui clean