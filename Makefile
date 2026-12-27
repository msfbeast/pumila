# ProjectMalum-Pi3 standalone build and boot targets
PYTHON ?= python3
WORK ?= build/work
# make sdcard: serial (3.3 V adapter, takes input) or screen (HDMI, output only)
CONSOLE ?= serial

.PHONY: help test audit xlate shim boot boot-ramdisk sdcard

help:
	@echo "ProjectMalum-Pi3 (macOS 27.2.1 vma2 on Raspberry Pi 3 / BCM2837)"
	@echo ""
	@echo "Targets:"
	@echo "  make test          Run translation unit tests"
	@echo "  make audit         Run repository hygiene audit"
	@echo "  make xlate         Translate vma2_raw.img -> vma2_arm64_pi3.img (ARMv8.0-A)"
	@echo "  make shim          Compile and inject Cortex-A53 EL1/EL0 shim + LSE handler"
	@echo "  make boot          Boot kernel only in QEMU raspi3b (serial)"
	@echo "  make boot-ramdisk  Boot kernel + 356 MiB APFS Restore RAMDisk in QEMU raspi3b"
	@echo "  make sdcard        Build the boot files for a physical Pi 3 in build/sdcard (CONSOLE=serial or screen)"

test:
	$(PYTHON) -m unittest discover -s tests -p test_xlate.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_crypto.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_sd.py -v

audit:
	$(PYTHON) scripts/audit_repo.py

xlate:
	$(PYTHON) malum-xlate/malum_xlate.py --arch armv8 --out $(WORK)/vma2_arm64_pi3.img

shim:
	$(PYTHON) malum-xlate/pi3/pi3_el1_shim.py --kc-in $(WORK)/vma2_arm64_pi3.img --kc-out $(WORK)/vma2_arm64_pi3_e.img

boot:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --timeout 20

boot-ramdisk:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --with-ramdisk --timeout 40

sdcard:
	$(PYTHON) malum-xlate/pi3/build_sd_pi3.py --console $(CONSOLE)
