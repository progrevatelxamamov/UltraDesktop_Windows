# Nuke built-in rules.
.SUFFIXES:

# Delete the target of a failed recipe.
.DELETE_ON_ERROR:

# Default user QEMU flags. These are appended to the QEMU command calls.
QEMUFLAGS := -m 2G -drive file=disk.img,format=raw,if=none,id=nvme0 \
    -device nvme,drive=nvme0,serial=12345678

# Internal QEMU flags that should not be changed by the user.
override QEMU_MACHINE_FLAGS := \
    -M q35
override QEMU_UEFI_FLAGS := \
    -drive if=pflash,unit=0,format=raw,file=edk2-ovmf-bins/ovmf-code-x86_64.fd,readonly=on

override IMAGE_NAME := template

# User controllable size of the HDD image, in MiB. 512 like the .img
# default: the ESP carries the NVIDIA firmware (limine modules) too.
HDD_SIZE := 512

# Internal HDD geometry that should not be changed by the user. Older mtools
# require one; 64 heads of 32 sectors make a cylinder exactly 1 MiB in size.
override HDD_HEADS := 64
override HDD_SECTORS_PER_TRACK := 32
override HDD_CYLINDER_SECTORS := $(shell echo $$(( $(HDD_HEADS) * $(HDD_SECTORS_PER_TRACK) )))

# Internal HDD partition layout that should not be changed by the user. The
# image layout is GPT: partition 1 is the ESP, and partition 2 is an EF02
# BIOS boot partition inside the first cylinder (LBA 34..2047), which
# limine bios-install needs on GPT to embed its BIOS stage 2. Never add
# sgdisk -m/--gpttombr here: that converts the table back to MBR and
# destroys the GPT GUIDs that write_image patches into limine.conf and
# the kernel resolves the root filesystem by. The first cylinder is
# otherwise left to the GPT structures, and the last two to the backup GPT.
override BIOSBOOT_PART_START := 34
override BIOSBOOT_PART_END := $(shell echo $$(( $(HDD_CYLINDER_SECTORS) - 1 )))
override HDD_PART_START := $(HDD_CYLINDER_SECTORS)
override HDD_PART_SECTORS := $(shell echo $$(( ($(HDD_SIZE) - 2) * $(HDD_CYLINDER_SECTORS) )))
override HDD_PART_END := $(shell echo $$(( $(HDD_PART_START) + $(HDD_PART_SECTORS) - 1 )))
override HDD_PART_OFFSET := $(shell echo $$(( $(HDD_PART_START) * 512 )))

# User controllable size of the .img disk, in MiB. Bigger than the HDD default
# because the ESP also carries the NVIDIA GSP firmware payload from osdata/
# (gsp-570.144.bin alone is around a hundred megabytes).
IMG_SIZE := 512

# Размер ESP (FAT) в MiB: загрузчик, ядро, EFI и файлы для limine-модулей.
# Всё остальное место занимает корневой раздел ext4 (GPT 3).
ESP_SIZE := 256

override IMG_PART_START := $(HDD_CYLINDER_SECTORS)
override IMG_PART_SECTORS := $(shell echo $$(( $(ESP_SIZE) * $(HDD_CYLINDER_SECTORS) )))
override IMG_PART_END := $(shell echo $$(( $(IMG_PART_START) + $(IMG_PART_SECTORS) - 1 )))
override IMG_PART_OFFSET := $(shell echo $$(( $(IMG_PART_START) * 512 )))

# Корневой раздел ext4 (GPT 3, тип Linux filesystem): всё после ESP до конца
# области разделов (последний цилиндр остаётся под backup GPT).
override ROOT_PART_START := $(shell echo $$(( $(IMG_PART_END) + 1 )))
override ROOT_PART_SECTORS := $(shell echo $$(( ($(IMG_SIZE) - 2) * $(HDD_CYLINDER_SECTORS) - $(IMG_PART_SECTORS) )))
override ROOT_PART_END := $(shell echo $$(( $(ROOT_PART_START) + $(ROOT_PART_SECTORS) - 1 )))
override ROOT_PART_OFFSET := $(shell echo $$(( $(ROOT_PART_START) * 512 )))

# Toolchain for building the 'limine' executable for the host.
HOST_CC := cc
HOST_CFLAGS := -g -O2 -pipe
HOST_CPPFLAGS :=
HOST_LDFLAGS :=
HOST_LIBS :=

.PHONY: all
all: $(IMAGE_NAME).img

.PHONY: all-img
all-img: $(IMAGE_NAME).img

.PHONY: all-hdd
all-hdd: $(IMAGE_NAME).hdd

.PHONY: all-iso
all-iso: $(IMAGE_NAME).iso

.PHONY: run
run: $(IMAGE_NAME).iso
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		-cdrom $(IMAGE_NAME).iso \
		-boot d \
		$(QEMUFLAGS)

.PHONY: run-uefi
run-uefi: edk2-ovmf-bins $(IMAGE_NAME).iso
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		$(QEMU_UEFI_FLAGS) \
		-cdrom $(IMAGE_NAME).iso \
		-boot d \
		$(QEMUFLAGS)

.PHONY: run-hdd
run-hdd: $(IMAGE_NAME).hdd
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		-hda $(IMAGE_NAME).hdd \
		$(QEMUFLAGS)

.PHONY: run-hdd-uefi
run-hdd-uefi: edk2-ovmf-bins $(IMAGE_NAME).hdd
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		$(QEMU_UEFI_FLAGS) \
		-hda $(IMAGE_NAME).hdd \
		$(QEMUFLAGS)

.PHONY: run-img
run-img: $(IMAGE_NAME).img
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		-hda $(IMAGE_NAME).img \
		$(QEMUFLAGS)

.PHONY: run-img-uefi
run-img-uefi: edk2-ovmf-bins $(IMAGE_NAME).img
	qemu-system-x86_64 \
		$(QEMU_MACHINE_FLAGS) \
		$(QEMU_UEFI_FLAGS) \
		-hda $(IMAGE_NAME).img \
		$(QEMUFLAGS)

.INTERMEDIATE: edk2-ovmf-bins.tar.gz
edk2-ovmf-bins.tar.gz:
	curl -fL -o $@ https://github.com/osdev0/edk2-ovmf-stable-bins/releases/latest/download/edk2-ovmf-bins.tar.gz

edk2-ovmf-bins: edk2-ovmf-bins.tar.gz
	rm -rf edk2-ovmf-bins
	gunzip < edk2-ovmf-bins.tar.gz | tar -xf -

.INTERMEDIATE: limine-binary.tar.gz
limine-binary.tar.gz:
	curl -fL -o $@ https://github.com/Limine-Bootloader/Limine/releases/latest/download/limine-binary.tar.gz

limine-binary/limine: limine-binary.tar.gz
	rm -rf limine-binary
	gunzip < limine-binary.tar.gz | tar -xf -
	$(MAKE) -C limine-binary \
		CC="$(HOST_CC)" \
		CFLAGS="$(HOST_CFLAGS)" \
		CPPFLAGS="$(HOST_CPPFLAGS)" \
		LDFLAGS="$(HOST_LDFLAGS)" \
		LIBS="$(HOST_LIBS)"

kernel/.deps-obtained:
	./kernel/get-deps

.PHONY: kernel
kernel: kernel/.deps-obtained
	$(MAKE) -C kernel

$(IMAGE_NAME).iso: limine-binary/limine kernel
	rm -rf iso_root
	mkdir -p iso_root/boot
	cp -v kernel/bin/kernel iso_root/boot/
	mkdir -p iso_root/boot/limine
	cp -v limine.conf limine-binary/limine-bios.sys limine-binary/limine-bios-cd.bin limine-binary/limine-uefi-cd.bin iso_root/boot/limine/
	mkdir -p iso_root/EFI/BOOT
	cp -v limine-binary/BOOTX64.EFI iso_root/EFI/BOOT/
	cp -v limine-binary/BOOTIA32.EFI iso_root/EFI/BOOT/
	cp -r -v bootimage/* iso_root/
	cp -r -v osdata/firmware iso_root/
	xorriso -as mkisofs -R -r -J -b boot/limine/limine-bios-cd.bin \
		-no-emul-boot -boot-load-size 4 -boot-info-table -hfsplus \
		-apm-block-size 2048 --efi-boot boot/limine/limine-uefi-cd.bin \
		-efi-boot-part --efi-boot-image --protective-msdos-label \
		iso_root -o $(IMAGE_NAME).iso
	./limine-binary/limine bios-install $(IMAGE_NAME).iso
	rm -rf iso_root

$(IMAGE_NAME).hdd: limine-binary/limine kernel
	rm -f $(IMAGE_NAME).hdd
	dd if=/dev/zero bs=1024k count=0 seek=$(HDD_SIZE) of=$(IMAGE_NAME).hdd
	PATH=$$PATH:/usr/sbin:/sbin sgdisk $(IMAGE_NAME).hdd -a 1 -n 1:$(HDD_PART_START):$(HDD_PART_END) -t 1:ef00 -n 2:$(BIOSBOOT_PART_START):$(BIOSBOOT_PART_END) -t 2:ef02
	./limine-binary/limine bios-install $(IMAGE_NAME).hdd
	mformat -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) -T $(HDD_PART_SECTORS) -h $(HDD_HEADS) -s $(HDD_SECTORS_PER_TRACK) ::
	mmd -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) kernel/bin/kernel ::/boot
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine.conf limine-binary/limine-bios.sys ::/boot/limine
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine-binary/BOOTX64.EFI ::/EFI/BOOT
	mcopy -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) limine-binary/BOOTIA32.EFI ::/EFI/BOOT
	if [ -n "$$(ls -A bootimage 2>/dev/null)" ]; then mcopy -s -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) bootimage/* ::/; fi
	if [ -n "$$(ls -A osdata 2>/dev/null)" ]; then mcopy -s -i $(IMAGE_NAME).hdd@@$(HDD_PART_OFFSET) osdata/* ::/; fi

# Default disk image: ESP (FAT) + root ext4. bootimage/ is copied onto the
# ESP root and carries the Limine modules from limine.conf (bootlogo.bmp,
# Drivers/serial.ko); osdata/firmware/nvidia is also copied to the ESP as
# the NVIDIA limine modules (boot():/firmware/nvidia/...). osdata/ goes to
# the root ext4 partition (GPT 3) and
# carries the runtime payload (NVIDIA GSP firmware, userland, ...) loaded
# at runtime through VFS; neither is built into the kernel.
$(IMAGE_NAME).img: limine-binary/limine kernel
	rm -f $(IMAGE_NAME).img
	dd if=/dev/zero bs=1024k count=0 seek=$(IMG_SIZE) of=$(IMAGE_NAME).img
	PATH=$$PATH:/usr/sbin:/sbin sgdisk $(IMAGE_NAME).img -a 1 -n 1:$(IMG_PART_START):$(IMG_PART_END) -t 1:ef00 -n 2:$(BIOSBOOT_PART_START):$(BIOSBOOT_PART_END) -t 2:ef02 -n 3:$(ROOT_PART_START):$(ROOT_PART_END) -t 3:8300 -c 3:ultraroot
	./limine-binary/limine bios-install $(IMAGE_NAME).img
	mformat -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) -T $(IMG_PART_SECTORS) -h $(HDD_HEADS) -s $(HDD_SECTORS_PER_TRACK) ::
	mmd -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) ::/EFI ::/EFI/BOOT ::/boot ::/boot/limine ::/firmware
	mcopy -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) kernel/bin/kernel ::/boot
	mcopy -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) limine.conf limine-binary/limine-bios.sys ::/boot/limine
	mcopy -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) limine-binary/BOOTX64.EFI ::/EFI/BOOT
	mcopy -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) limine-binary/BOOTIA32.EFI ::/EFI/BOOT
	if [ -n "$$(ls -A bootimage 2>/dev/null)" ]; then mcopy -s -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) bootimage/* ::/; fi
	# Прошивки NVIDIA нужны ESP: limine грузит модули boot():/firmware/nvidia/...
	# до ядра. На корень ext4 (osdata/) их не кладём, иначе limine их не найдёт.
	mcopy -s -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) osdata/firmware/nvidia ::/firmware/
	PATH=$$PATH:/usr/sbin:/sbin command -v mkfs.ext4 >/dev/null || { echo "mkfs.ext4 не найден: нужен e2fsprogs"; exit 1; }
	STG=$$(mktemp -d); trap "rm -rf $$STG $(IMAGE_NAME).root.ext4" EXIT; \
	cp -a osdata/. $$STG/ && \
	PATH=$$PATH:/usr/sbin:/sbin mkfs.ext4 -q -F -L ultraroot -O ^metadata_csum,^64bit,^resize_inode -E root_owner=0:0 -d $$STG $(IMAGE_NAME).root.ext4 $$(( $(ROOT_PART_SECTORS) / 2 ))k && \
	dd if=$(IMAGE_NAME).root.ext4 of=$(IMAGE_NAME).img bs=512 seek=$(ROOT_PART_START) conv=notrunc status=none

# make write_image /dev/sdX   (или: make write_image DEV=/dev/sdX)
# Записывает $(IMAGE_NAME).img на блочное устройство. Перед записью в
# limine.conf внутри образа прописываются реальные GUID диска и корневого
# раздела из GPT этого самого образа (sgdisk пересоздаёт их при каждой
# сборке .img). Ядро резолвит корень по GUID из cmdline, поэтому порядок
# перечисления дисков не важен: корень найдётся и на USB-флешке,
# определённой позже NVMe.
WRITE_IMAGE_DEV := $(DEV)
ifeq ($(WRITE_IMAGE_DEV),)
WRITE_IMAGE_DEV := $(filter /dev/%,$(MAKECMDGOALS))
endif

.PHONY: write_image
write_image: $(IMAGE_NAME).img
	@test -n "$(WRITE_IMAGE_DEV)" || { echo "usage: make write_image /dev/sdX"; exit 1; }
	@test -b "$(WRITE_IMAGE_DEV)" || { echo "$(WRITE_IMAGE_DEV): not a block device"; exit 1; }
	@GUIDRE='[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}'; \
	ZEROGUID='00000000-0000-0000-0000-000000000000'; \
	DISK_GUID=$$(PATH=$$PATH:/usr/sbin:/sbin sgdisk --print-guid $(IMAGE_NAME).img 2>/dev/null | grep -Eo "$$GUIDRE" | head -1); \
	PART_GUID=$$(PATH=$$PATH:/usr/sbin:/sbin sgdisk -i 3 $(IMAGE_NAME).img 2>/dev/null | grep -Eo "$$GUIDRE" | tail -1); \
	if [ -z "$$DISK_GUID" ] || [ -z "$$PART_GUID" ] || [ "$$DISK_GUID" = "$$ZEROGUID" ] || [ "$$PART_GUID" = "$$ZEROGUID" ]; then \
		echo "write_image: sgdisk GUIDs missing/zero, trying python3 GPT parse (repairs zero GUIDs in the image)"; \
		eval $$(python3 scripts/gpt_guids.py $(IMAGE_NAME).img 3); \
	fi; \
	if [ -z "$$DISK_GUID" ] || [ -z "$$PART_GUID" ] || [ "$$DISK_GUID" = "$$ZEROGUID" ] || [ "$$PART_GUID" = "$$ZEROGUID" ]; then \
		echo "write_image: cannot read GPT GUIDs from $(IMAGE_NAME).img; sgdisk raw output:"; \
		PATH=$$PATH:/usr/sbin:/sbin sgdisk --print-guid $(IMAGE_NAME).img; \
		PATH=$$PATH:/usr/sbin:/sbin sgdisk -i 3 $(IMAGE_NAME).img; \
		exit 1; \
	fi; \
	echo "write_image: disk GUID=$$DISK_GUID part GUID=$$PART_GUID"; \
	TMP=$$(mktemp -d); trap "rm -rf $$TMP" EXIT; \
	mcopy -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) ::/boot/limine/limine.conf $$TMP/limine.conf && \
	sed -i "s/rootdisk=[0-9A-Fa-f-]\{36\}/rootdisk=$$DISK_GUID/; s/rootpart=[0-9A-Fa-f-]\{36\}/rootpart=$$PART_GUID/" $$TMP/limine.conf && \
	grep -q "rootdisk=$$DISK_GUID" $$TMP/limine.conf && grep -q "rootpart=$$PART_GUID" $$TMP/limine.conf || { echo "write_image: failed to patch limine.conf"; exit 1; }; \
	mcopy -o -i $(IMAGE_NAME).img@@$(IMG_PART_OFFSET) $$TMP/limine.conf ::/boot/limine/limine.conf && \
	echo "write_image: limine.conf inside $(IMAGE_NAME).img patched"
	@echo "=== writing $(IMAGE_NAME).img -> $(WRITE_IMAGE_DEV) (ALL DATA on $(WRITE_IMAGE_DEV) WILL BE LOST) ==="
	dd if=$(IMAGE_NAME).img of=$(WRITE_IMAGE_DEV) bs=4M status=progress conv=fsync
	sync
	@echo "write_image: done, UltraOS will resolve root by GUID on $(WRITE_IMAGE_DEV)"

.PHONY: clean
clean:
	$(MAKE) -C kernel clean
	rm -rf iso_root $(IMAGE_NAME).iso $(IMAGE_NAME).hdd $(IMAGE_NAME).img

.PHONY: distclean
distclean: clean
	$(MAKE) -C kernel distclean
	rm -rf limine-binary limine-binary.tar.gz edk2-ovmf-bins edk2-ovmf-bins.tar.gz
