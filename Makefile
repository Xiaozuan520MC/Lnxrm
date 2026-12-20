# Copyright 2026 Xiaozuan520MC
#
# Licensed under the Apache License, Version 2.0 (the "License");
# you may not use this file except in compliance with the License.
# You may obtain a copy of the License at
#
#     http://www.apache.org/licenses/LICENSE-2.0
#
# Unless required by applicable law or agreed to in writing, software
# distributed under the License is distributed on an "AS IS" BASIS,
# WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
# See the License for the specific language governing permissions and
# limitations under the License.

CROSS   :=
CC      := $(CROSS)clang
LD      := $(CROSS)ld.lld
OBJCOPY := $(CROSS)llvm-objcopy
NASM    := nasm -w-implicit-abs-deprecated
PYTHON3 := python3

BUILD   := build
ARCHDIR := arch/x86_64/boot

INSTALL_DIR ?= $(BUILD)/install

ISO_TREE := $(BUILD)/iso
ISO_CFG  := $(ISO_TREE)/boot/grub/grub.cfg
ISO_KRN  := $(ISO_TREE)/boot/bzImage
ISO      := $(BUILD)/lnxrm.iso

KTEST ?= 0
ifeq ($(KTEST),1)
KTEST_DIR  := ktest
KTEST_DEFS := -DCONFIG_KTEST=1
else
KTEST_DIR  :=
KTEST_DEFS :=
endif

OBJDIR    := $(BUILD)/obj$(KTEST)
MODE_MARK := $(BUILD)/.mode-$(KTEST)

WARN      := -Wall -Wextra -Wno-unused-parameter
BASEFLAGS := -ffreestanding -fno-omit-frame-pointer -fno-pic -fno-pie \
             -fstack-protector-strong -mstack-protector-guard=global \
             -fstack-clash-protection -ftrivial-auto-var-init=zero \
             -mno-red-zone -mno-mmx -mno-sse -mno-sse2 -mcmodel=kernel \
             -Os -g $(WARN) -Iinclude -I. -Iarch -Iarch/x86_64/include -Iktest/include -MMD -MP \
             -ffunction-sections -fdata-sections $(KTEST_DEFS)
KERNFLAGS := $(BASEFLAGS) -std=gnu11

MAKEFLAGS += --no-print-directory
.DELETE_ON_ERROR:
.NOTPARALLEL: $(BUILD)/decompress_head.o $(BUILD)/decompress.elf \
              $(BUILD)/decompress.bin $(BUILD)/bzImage

KVM          ?= $(shell test -r /dev/kvm && test -w /dev/kvm && echo --enable-kvm)
MACHINE      ?= q35
GRUB_TIMEOUT ?= 0

CMDLINE ?=
ifneq ($(CMDLINE),)
RUN_APPEND := -append "$(CMDLINE)"
endif

DISK ?= 1
ifeq ($(DISK),1)
RUN_DEPS  := $(BUILD)/disk.img
RUN_DRIVE := -drive file=$(BUILD)/disk.img,format=raw,if=ide,index=0,media=disk
endif

SMOKE_QEMU_ARGS ?= -machine q35

KASM_ALL := $(shell find arch -name '*.S' 2>/dev/null)
KASM     := $(filter-out arch/x86_64/boot/trampoline.S arch/x86_64/boot/decompress_head.S,$(KASM_ALL))

ARCH_SRC_C  := $(shell find arch -name '*.c' 2>/dev/null)
ARCH_C_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(ARCH_SRC_C))
ARCH_S_OBJS := $(patsubst %.S,$(OBJDIR)/%.o,$(KASM))

KERN_SRC_C  := $(shell find kernel -name '*.c' 2>/dev/null)
KTEST_SRC_C := $(if $(KTEST_DIR),$(shell find $(KTEST_DIR) -name '*.c' 2>/dev/null))

KERN_OBJS  := $(patsubst %.c,$(OBJDIR)/%.o,$(KERN_SRC_C))
KTEST_OBJS := $(patsubst %.c,$(OBJDIR)/%.o,$(KTEST_SRC_C))

KOBJ_C   := $(KERN_OBJS) $(ARCH_C_OBJS) $(KTEST_OBJS)
KOBJ_ASM := $(ARCH_S_OBJS) $(OBJDIR)/trampoline.o
KOBJ     := $(KOBJ_C) $(KOBJ_ASM)

USER_PROGS := $(notdir $(basename $(wildcard userland/bin/*.c)))
USER_ELFS  := $(addprefix $(BUILD)/user/,$(USER_PROGS))

M2_LIBS    := $(BUILD)/lib/m2/libm2deep.so $(BUILD)/lib/m2/libm2dir.so
M2_LIBS_DISK := $(foreach l,$(M2_LIBS),$(l)=/lib/m2/$(notdir $(l)))
USER_LIBS  := $(BUILD)/lib/ld.so $(BUILD)/lib/libulib.so $(BUILD)/lib/libs4.so \
              $(BUILD)/lib/libdl1.so $(BUILD)/lib/libm2base.so \
              $(BUILD)/lib/libm2alt.so $(BUILD)/lib/libm2deep.so \
              $(BUILD)/lib/libm2dir.so $(M2_LIBS)

MOD_PROGS  := $(notdir $(basename $(wildcard userland/mod/*.c)))
MOD_ELFS   := $(addprefix $(BUILD)/mod/,$(addsuffix .km,$(MOD_PROGS)))

SHORT = $(patsubst $(BUILD)/%,%,$(patsubst $(OBJDIR)/%,%,$@))

.PHONY: all clean run ahci user mod install smoke imageiso help
all: $(BUILD)/bzImage

$(OBJDIR)/%.o: %.c | $(OBJDIR)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(KERNFLAGS) -MMD -MP -c -o $@ $<

$(OBJDIR)/arch/%.o: arch/%.S | $(OBJDIR)
	@mkdir -p $(dir $@)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f elf64 -F dwarf -g -o $@ $<

$(BUILD)/trampoline.bin: arch/x86_64/boot/trampoline.S | $(BUILD)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f bin -o $@ $<

$(OBJDIR)/trampoline.o: $(BUILD)/trampoline.bin | $(OBJDIR)
	@printf "  OBJCOPY $(SHORT)\n"
	@$(OBJCOPY) -I binary -O elf64-x86-64 -B i386:x86-64 \
	  --rename-section .data=.trampoline $< $@ \
	  --redefine-sym _binary_build_trampoline_bin_start=trampoline_start \
	  --redefine-sym _binary_build_trampoline_bin_end=trampoline_end

$(BUILD):
	@mkdir -p $@

$(OBJDIR):
	@mkdir -p $@

$(MODE_MARK): | $(BUILD)
	@rm -f $(BUILD)/.mode-*
	@touch $@

# KASLR relocation table (scripts/gen_relocs.py, .krelocs last in the image).
# It is generated from a first link that carries an empty placeholder, then
# linked in for real: the table goes after every relocation site, so growing
# it cannot move one and the two links agree (scripts/gen_relocs.py check).
$(BUILD)/krelocs_stub.S: | $(BUILD)
	@printf 'section .krelocs\n\talign 8\n\ttimes 16 db 0\n' > $@

$(BUILD)/krelocs_stub.o: $(BUILD)/krelocs_stub.S | $(OBJDIR)
	@$(NASM) -f elf64 -o $@ $<

$(BUILD)/krelocs.S: $(BUILD)/krelocs.bin | $(BUILD)
	@printf 'section .krelocs\n\talign 8\n\tincbin "%s"\n' $< > $@

$(BUILD)/krelocs.o: $(BUILD)/krelocs.S | $(OBJDIR)
	@$(NASM) -f elf64 -o $@ $<

$(BUILD)/vmlinux.stage1.elf: $(KOBJ) $(ARCHDIR)/kernel.ld $(BUILD)/krelocs_stub.o $(MODE_MARK)
	@printf "  LD      $(SHORT)\n"
	@$(LD) -T $(ARCHDIR)/kernel.ld --gc-sections --emit-relocs -o $@ $(KOBJ) \
	      $(BUILD)/krelocs_stub.o

$(BUILD)/krelocs.bin: $(BUILD)/vmlinux.stage1.elf scripts/gen_relocs.py
	@$(PYTHON3) scripts/gen_relocs.py $< $@

$(BUILD)/vmlinux.elf: $(KOBJ) $(ARCHDIR)/kernel.ld $(BUILD)/krelocs.o $(MODE_MARK)
	@printf "  LD      $(SHORT)\n"
	@$(LD) -T $(ARCHDIR)/kernel.ld --gc-sections --emit-relocs -o $@ $(KOBJ) \
	      $(BUILD)/krelocs.o -Map $(BUILD)/vmlinux.map
	@$(PYTHON3) scripts/gen_relocs.py check $@ $(BUILD)/krelocs.bin

$(BUILD)/vmlinux.bin: $(BUILD)/vmlinux.elf
	@$(OBJCOPY) -O binary $< $@

$(BUILD)/inflate.o: kernel/lib/inflate.c | $(OBJDIR)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(KERNFLAGS) -fno-stack-protector -fno-stack-clash-protection \
	      -ftrivial-auto-var-init=uninitialized -D__LNXRM_KERNEL__ -MMD -MP -c -o $@ $<

$(BUILD)/inflate.elf: $(BUILD)/inflate.o $(ARCHDIR)/inflate.ld | $(OBJDIR)
	@printf "  LD      $(SHORT)\n"
	@$(LD) -T $(ARCHDIR)/inflate.ld -o $@ $(BUILD)/inflate.o

$(BUILD)/compressed_size.S: $(BUILD)/vmlinux.bin.gz | $(BUILD)
	@printf 'section .rodata\n\tglobal compressed_size\ncompressed_size:\n\tdq %s\n' $$(stat -c%s $(BUILD)/vmlinux.bin.gz) > $@

$(BUILD)/compressed_size.o: $(BUILD)/compressed_size.S | $(OBJDIR)
	@mkdir -p $(dir $@)
	@$(NASM) -f elf64 -o $@ $<

$(BUILD)/inflate_main.S: $(BUILD)/inflate.elf | $(BUILD)
	@printf 'section .text\n\tglobal inflate_main_addr\ninflate_main_addr:\n\tdq 0x%s\n' $$(nm $(BUILD)/inflate.elf | awk '/ T inflate_main$$/{print $$1}') > $@

$(BUILD)/inflate_main.o: $(BUILD)/inflate_main.S | $(OBJDIR)
	@mkdir -p $(dir $@)
	@$(NASM) -f elf64 -o $@ $<

$(BUILD)/kernel_entry.S: $(BUILD)/vmlinux.elf | $(BUILD)
	@printf 'section .rodata\n\tglobal kernel_entry_addr\nkernel_entry_addr:\n\tdq 0x%s\n' $$(nm $(BUILD)/vmlinux.elf | awk '/ kernel_entry_phys$$/{print $$1}') > $@

$(BUILD)/kernel_entry.o: $(BUILD)/kernel_entry.S | $(OBJDIR)
	@mkdir -p $(dir $@)
	@$(NASM) -f elf64 -o $@ $<

$(BUILD)/decompress_head.o: $(ARCHDIR)/decompress_head.S $(BUILD)/inflate.elf | $(OBJDIR)
	@mkdir -p $(dir $@)
	@printf "  NASM    $(SHORT)\n"
	@$(OBJCOPY) -O binary $(BUILD)/inflate.elf $(BUILD)/inflate.bin && \
	 $(NASM) -f elf64 -F dwarf -g -o $@ $<

$(BUILD)/decompress.elf: $(BUILD)/decompress_head.o $(BUILD)/compressed_size.o $(BUILD)/inflate_main.o $(BUILD)/kernel_entry.o $(ARCHDIR)/decompress.ld | $(OBJDIR)
	@printf "  LD      $(SHORT)\n"
	@$(LD) -T $(ARCHDIR)/decompress.ld -o $@ $(BUILD)/decompress_head.o $(BUILD)/compressed_size.o $(BUILD)/inflate_main.o $(BUILD)/kernel_entry.o

$(BUILD)/decompress.bin: $(BUILD)/decompress.elf | $(BUILD)
	@$(OBJCOPY) -O binary $< $@
	@$(PYTHON3) -c "d=open('$@','rb').read();pad=(512-len(d)%512)%512;open('$@','wb').write(d+b'\x00'*pad)"

$(BUILD)/vmlinux.bin.gz: $(BUILD)/vmlinux.bin | $(BUILD)
	@printf "  GZIP    $(SHORT)\n"
	@gzip -n -9 < $< > $@

$(BUILD)/setup.bin: $(ARCHDIR)/setup.asm $(BUILD)/decompress.elf | $(BUILD)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f bin -o $@ $<
	@$(PYTHON3) -c "d=open('$@','rb').read();pad=(2048-len(d)%2048)%2048;open('$@','wb').write(d+b'\x00'*pad)"
	@$(PYTHON3) scripts/bzimage.py patch-setup $@ 0x$$(nm $(BUILD)/decompress.elf | awk '/ T decompress_entry64$$/{print $$1}')

$(BUILD)/bzImage: $(BUILD)/setup.bin $(BUILD)/decompress.bin $(BUILD)/vmlinux.bin.gz
	@printf "  BZIMAGE $(SHORT)\n"
	@$(PYTHON3) scripts/bzimage.py check $(BUILD)/vmlinux.bin $(BUILD)/vmlinux.bin.gz
	@cat $(BUILD)/setup.bin $(BUILD)/decompress.bin $(BUILD)/vmlinux.bin.gz > $@
	@$(PYTHON3) scripts/bzimage.py patch $@ $$(stat -c%s $(BUILD)/setup.bin) \
	  $$(nm $(BUILD)/decompress.elf | awk '/ T efi_handover_entry$$/{print "0x" $$1}')
	@printf "  SIZE    %s bytes\n" $$(stat -c%s $@)
	@printf "  Done!\n"

user:
	@$(MAKE) -C userland BUILD=$(abspath $(BUILD))

mod:
	@$(MAKE) -C userland BUILD=$(abspath $(BUILD)) mod

install: user mod $(BUILD)/README.md
	@printf "  INSTALL $(INSTALL_DIR)\n"
	@mkdir -p $(INSTALL_DIR)/bin $(INSTALL_DIR)/mod $(INSTALL_DIR)/lib \
	          $(INSTALL_DIR)/lib/m2
	@cp -f $(USER_ELFS) $(INSTALL_DIR)/bin/
	@cp -f $(MOD_ELFS) $(INSTALL_DIR)/mod/
	@cp -f $(filter-out $(M2_LIBS),$(USER_LIBS)) $(INSTALL_DIR)/lib/
	@cp -f $(M2_LIBS) $(INSTALL_DIR)/lib/m2/
	@cp -f $(BUILD)/README.md $(INSTALL_DIR)/README.md

$(USER_ELFS): $(BUILD)/user/%: userland/bin/%.c userland/lib/ulib.c userland/lib/crt0.S | user
	@test -f $@

$(USER_LIBS): | user
	@test -f $@

$(MOD_ELFS): $(BUILD)/mod/%.km: userland/mod/%.c userland/lib/ulib.c userland/lib/crt0.S | mod
	@test -f $@

$(BUILD)/README.md: | $(BUILD)
	@echo "A tiny unix-like kernel in ASM + C!" > $@

$(BUILD)/disk.img: Makefile scripts/pack_img.py $(BUILD)/README.md $(USER_ELFS) $(USER_LIBS) $(MOD_ELFS)
	@printf "  DISK    $(SHORT)\n"
	@for t in mke2fs debugfs; do \
	  command -v $$t >/dev/null 2>&1 || { \
	    echo "error: $$t not found -- install e2fsprogs (mke2fs, debugfs, e2fsck)"; \
	    exit 1; }; \
	done
	@$(PYTHON3) scripts/pack_img.py $(BUILD) $(BUILD)/README.md $@ \
	       --user-elfs $(USER_ELFS) \
	       --libs $(filter-out $(M2_LIBS),$(USER_LIBS)) $(M2_LIBS_DISK) \
	       --mods $(MOD_ELFS)

run: user build/bzImage $(RUN_DEPS)
	@qemu-system-x86_64 $(KVM) -machine $(MACHINE) -m 256 -smp 2 -cpu qemu64,+smep,+smap \
	  -kernel build/bzImage $(RUN_APPEND) $(RUN_DRIVE) \
	  -serial stdio -no-reboot

ahci: run

smoke:
	@MAKEFLAGS="$(filter-out KTEST=%,$(MAKEFLAGS))" KTEST=1 \
	  $(PYTHON3) scripts/smoke_test.py --qemu-args "$(SMOKE_QEMU_ARGS)" $(SMOKE_FLAGS)

imageiso: $(ISO)

$(ISO_CFG): | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  GRUB    $(SHORT)\n"
	@printf '%s\n' \
	  'serial --unit=0 --speed=115200' \
	  'terminal_output serial console' \
	  "set timeout=$(GRUB_TIMEOUT)" \
	  'set default=0' \
	  'insmod all_video' \
	  'if [ "$${grub_platform}" = "efi" ]; then' \
	  '  insmod efi_gop' \
	  '  set gfxmode=1920x1080x32,auto' \
	  '  set gfxpayload=1920x1080x32,keep' \
	  'else' \
	  '  insmod vbe' \
	  '  set gfxmode=1920x1080x32,auto' \
	  '  set gfxpayload=1920x1080x32,keep' \
	  'fi' \
	  'menuentry "lnxrm" {' \
	  '  linux /boot/bzImage console=ttyS0' \
	  '  boot' \
	  '}' > $@

$(ISO_KRN): $(BUILD)/bzImage | $(BUILD)
	@mkdir -p $(dir $@)
	@cp $< $@

$(ISO): $(ISO_KRN) $(ISO_CFG)
	@command -v grub-mkrescue >/dev/null 2>&1 || { \
	  echo "error: grub-mkrescue not found -- install grub-pc-bin (Debian/Ubuntu)"; \
	  echo "       or grub2-pc / grub2-tools (Fedora) plus xorriso and mtools"; \
	  exit 1; }
	@printf "  ISO     $(SHORT)\n"
	@grub-mkrescue -o $@ $(ISO_TREE) >$(BUILD)/iso.log 2>&1 || { \
	  cat $(BUILD)/iso.log >&2; exit 1; }

clean:
	@rm -rf $(BUILD)
	@printf "CLEAN!\n"

help:
	@echo make
	@echo make clean
	@echo make user
	@echo make mod
	@echo 'make install INSTALL_DIR=<dir>'
	@echo make run
	@echo make smoke
	@echo make imageiso

-include $(KOBJ_C:.o=.d)
