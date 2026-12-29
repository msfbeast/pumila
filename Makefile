# Pumila (Project Malum on the Pi 3): standalone build and boot targets
PYTHON ?= python3
WORK ?= build/work
CPUS ?= 1
STRESS_SECONDS ?= 0
export CPUS STRESS_SECONDS
# make sdcard: serial (3.3 V adapter, takes input) or screen (HDMI, output only)
CONSOLE ?= serial

.PHONY: help test audit xlate shim gui boot boot-ramdisk smp-probe smp-check sdcard metal-cpu desktop-kernels desktop

help:
	@echo "Pumila (macOS 27.2.1 vma2 on Raspberry Pi 3 / BCM2837)"
	@echo ""
	@echo "Targets:"
	@echo "  make test          Run translation unit tests"
	@echo "  make audit         Run repository hygiene audit"
	@echo "  make xlate         Translate vma2_raw.img -> vma2_arm64_pi3.img (ARMv8.0-A)"
	@echo "  make shim          Compile and inject Cortex-A53 EL1/EL0 shim + LSE handler"
	@echo "  make gui           Add the display driver to the kernel -> vma2_arm64_pi3_gui.img (after make shim)"
	@echo "  make boot          Boot kernel only in QEMU raspi3b (serial)"
	@echo "  make boot-ramdisk  Boot kernel + 356 MiB APFS Restore RAMDisk in QEMU raspi3b"
	@echo "  make smp-check CPUS=4 [STRESS_SECONDS=1800]  Boot 1, 2 or 4 cores in QEMU and check workloads"
	@echo "  make smp-probe CPUS=2  Test secondary EL2 entry only in QEMU"
	@echo "  make desktop       Build the desktop disk and a card image from Apple's images (see PI3_README.md)"
	@echo "  make desktop-kernels  The one-core and four-core kernels for it"
	@echo "  make metal-cpu     The Metal plug-in that draws with the CPU"
	@echo "  make sdcard        Build the boot files for a physical Pi 3 in build/sdcard (CONSOLE=serial or screen)"

test:
	$(PYTHON) -m unittest discover -s tests -p test_pi3_clock.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_lse_fast.py -v
	$(PYTHON) -m unittest discover -s tests -p test_cpu_sums.py -v
	$(PYTHON) -m unittest discover -s tests -p test_xlate.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_crypto.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_simd.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_sd.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_desktop_cache.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_card.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_create.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_disk.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_profile.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_lib_atomics.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_smp.py -v
	$(PYTHON) -m unittest discover -s tests -p test_pi3_lse_inline.py -v
	$(PYTHON) -m unittest discover -s tests -p test_display.py -v
	$(PYTHON) -m unittest discover -s tests -p test_dwc2_host.py -v
	$(PYTHON) -m unittest discover -s tests -p test_cpu_blur.py -v
	$(PYTHON) -m unittest discover -s tests -p test_cpu_window.py -v

audit:
	$(PYTHON) scripts/audit_repo.py

xlate:
	$(PYTHON) malum-xlate/malum_xlate.py --arch armv8 --out $(WORK)/vma2_arm64_pi3.img

shim:
	$(PYTHON) malum-xlate/pi3/pi3_el1_shim.py --kc-in $(WORK)/vma2_arm64_pi3.img --kc-out $(WORK)/vma2_arm64_pi3_e.img

gui:
	$(PYTHON) malum-xlate/pi3/pi3_display_kext.py --kc-ref $(WORK)/vma2_arm64_pi3.img --kc-in $(WORK)/vma2_arm64_pi3_e.img --kc-out $(WORK)/vma2_arm64_pi3_gui.img

metal-cpu:
	$(PYTHON) malum-metal/cpu/build_cpu_plugin.py

# One core and four: they differ in how the kernel's own atomics are made
desktop-kernels:
	mkdir -p $(WORK)/desktop1 $(WORK)/desktop4
	$(PYTHON) malum-xlate/pi3/pi3_el1_shim.py --library-atomics --work-dir $(WORK)/desktop1 --kc-in $(WORK)/vma2_arm64_pi3.img --kc-out $(WORK)/desktop1/shim.img
	$(PYTHON) malum-xlate/pi3/pi3_el1_shim.py --library-atomics --smp --work-dir $(WORK)/desktop4 --kc-in $(WORK)/vma2_arm64_pi3.img --kc-out $(WORK)/desktop4/shim.img
	$(PYTHON) malum-xlate/pi3/pi3_display_kext.py --kc-ref $(WORK)/vma2_arm64_pi3.img --kc-in $(WORK)/desktop1/shim.img --kc-out $(WORK)/desktop1.img --build-dir $(CURDIR)/build/malum-kext-pi3-desktop1
	$(PYTHON) malum-xlate/pi3/pi3_display_kext.py --kc-ref $(WORK)/vma2_arm64_pi3.img --kc-in $(WORK)/desktop4/shim.img --kc-out $(WORK)/desktop4.img --build-dir $(CURDIR)/build/malum-kext-pi3-desktop4

desktop:
	PYTHON="$(PYTHON)" WORK="$(WORK)" sh malum-xlate/pi3/desktop_image/all.sh

boot:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --cpus "$$CPUS" --timeout 20

boot-ramdisk:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --cpus "$$CPUS" --with-ramdisk --timeout 40

smp-check:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --cpus "$$CPUS" --with-ramdisk --stress-seconds "$$STRESS_SECONDS"

smp-probe:
	$(PYTHON) malum-xlate/pi3/boot_vma2_pi3_qemu.py --cpus "$$CPUS" --probe-secondary --with-ramdisk --timeout 20

sdcard:
	$(PYTHON) malum-xlate/pi3/build_sd_pi3.py --cpus "$$CPUS" --console $(CONSOLE)
