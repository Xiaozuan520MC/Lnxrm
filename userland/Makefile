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

CROSS   ?=
CC      := $(CROSS)clang
NASM    := nasm -w-implicit-abs-deprecated

WARN    := -Wall -Wextra -Wno-unused-parameter

BUILD   ?= $(abspath ../build)

MAKEFLAGS += --no-print-directory
.DELETE_ON_ERROR:

USERFLAGS := -ffreestanding -fno-stack-protector -fno-pic -fno-pie -O2 \
             -mcmodel=large $(WARN) \
             -mno-mmx -mno-sse -Ilib -I../include
USERLDFLAGS := -nostdlib -nostartfiles -static -fuse-ld=lld

USER_LINK_BASE := 0x7f8000400000

DYNFLAGS := -ffreestanding -fno-stack-protector -fPIC -O2 \
            $(WARN) \
            -mno-mmx -mno-sse -Ilib -I../include
DYNLDFLAGS := -nostdlib -nostartfiles -fuse-ld=lld -pie \
              -Wl,--dynamic-linker=/lib/ld.so \
              -Wl,--hash-style=gnu -Wl,-z,relro,-z,now

LIBDIR   := $(BUILD)/lib
LIBULIB  := $(LIBDIR)/libulib.so
LDSO     := $(LIBDIR)/ld.so
S4LIB    := $(LIBDIR)/libs4.so
DL1LIB   := $(LIBDIR)/libdl1.so
M2BASE   := $(LIBDIR)/libm2base.so
M2ALT    := $(LIBDIR)/libm2alt.so
M2DEEP   := $(LIBDIR)/m2/libm2deep.so
M2DEEP_DECOY := $(LIBDIR)/libm2deep.so
M2DIR    := $(LIBDIR)/m2/libm2dir.so
M2DIR_DECOY  := $(LIBDIR)/libm2dir.so
M2LIBS   := $(M2BASE) $(M2ALT) $(M2DEEP) $(M2DEEP_DECOY) $(M2DIR) $(M2DIR_DECOY)

USER_ALL_C := $(shell find bin -maxdepth 1 -name '*.c' 2>/dev/null)
UIMG      := $(patsubst bin/%.c,%,$(USER_ALL_C))

STATIC_PROGS := init
DYN_PROGS    := $(filter-out $(STATIC_PROGS) systest,$(UIMG))

MOD_ALL_C := $(shell find mod -maxdepth 1 -name '*.c' 2>/dev/null)
MODIMG    := $(patsubst mod/%.c,%,$(MOD_ALL_C))

USER_OBJDIR := $(BUILD)/usero
DYN_ELFS    := $(addprefix $(BUILD)/user/,$(DYN_PROGS))
STATIC_ELFS := $(addprefix $(BUILD)/user/,$(STATIC_PROGS))
SYSTEST_ELF := $(BUILD)/user/systest
SYSTEST_TOBJS := $(addprefix $(USER_OBJDIR)/pic/tlib/,$(addsuffix .o,t_ptest t_relro t_s4 t_dl))
USER_ELFS   := $(DYN_ELFS) $(STATIC_ELFS) $(SYSTEST_ELF)

MOD_ELFS    := $(addprefix $(BUILD)/mod/,$(addsuffix .km,$(MODIMG)))

SHORT = $(patsubst $(BUILD)/%,%,$@)

.PHONY: all mod clean
all: $(USER_ELFS) $(LDSO) $(LIBULIB) $(S4LIB) $(DL1LIB) $(M2LIBS)
mod: $(MOD_ELFS)

$(BUILD):
	@mkdir -p $@

$(USER_OBJDIR)/crt0.o: lib/crt0.S | $(BUILD)
	@mkdir -p $(USER_OBJDIR)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f elf64 -o $@ $<

$(USER_OBJDIR)/ulib.o: lib/ulib.c | $(BUILD)
	@mkdir -p $(USER_OBJDIR)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(USERFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/ulib.o: lib/ulib.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/static/%.o: bin/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(USERFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/%.o: bin/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/mod/%.o: mod/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/s4lib.o: lib/tlib/s4lib.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/dl1lib.o: lib/tlib/dl1lib.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/m2%.o: lib/tlib/m2%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/tlib/%.o: lib/tlib/%.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/pic/ldso/ldso.o: ldso/ldso.c | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  CC      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -MMD -MP -c -o $@ $<

$(USER_OBJDIR)/ldso/entry.o: ldso/entry.S | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f elf64 -o $@ $<

$(USER_OBJDIR)/ldso/dljmp.o: ldso/dljmp.S | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  NASM    $(SHORT)\n"
	@$(NASM) -f elf64 -o $@ $<

# ---- static programs (kernel_spawn: init) ------------------------------
$(STATIC_ELFS): $(BUILD)/user/%: $(USER_OBJDIR)/static/%.o $(USER_OBJDIR)/ulib.o $(USER_OBJDIR)/crt0.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(USERFLAGS) $(USERLDFLAGS) -Wl,-Ttext=$(USER_LINK_BASE) -o $@ $^

$(DYN_ELFS): $(BUILD)/user/%: $(USER_OBJDIR)/pic/%.o $(USER_OBJDIR)/crt0.o $(LIBULIB) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) $(DYNLDFLAGS) -L$(LIBDIR) -lulib \
	   -o $@ $(filter-out %.so,$^)

$(SYSTEST_ELF): $(USER_OBJDIR)/pic/systest.o $(SYSTEST_TOBJS) $(USER_OBJDIR)/crt0.o \
                $(LIBULIB) $(S4LIB) $(M2BASE) $(M2DEEP) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) $(DYNLDFLAGS) -Wl,-z,nocopyreloc \
	   -Wl,--enable-new-dtags -Wl,-rpath,/lib/m2 \
	   -Wl,-rpath-link,$(LIBDIR) -Wl,-rpath-link,$(LIBDIR)/m2 \
	   -Wl,--no-as-needed -L$(LIBDIR) -lulib -ls4 -lm2base \
	   -o $@ $(USER_OBJDIR)/pic/systest.o $(SYSTEST_TOBJS) $(USER_OBJDIR)/crt0.o

$(LIBULIB): $(USER_OBJDIR)/pic/ulib.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now \
	   -Wl,-soname,libulib.so -o $@ $^

$(S4LIB): $(USER_OBJDIR)/pic/s4lib.o $(LIBULIB) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=sysv -Wl,-z,relro,-z,now -Wl,-soname,libs4.so \
	   -Wl,--version-script=lib/tlib/libs4.map \
	   -L$(LIBDIR) -lulib -o $@ $(USER_OBJDIR)/pic/s4lib.o

$(DL1LIB): $(USER_OBJDIR)/pic/dl1lib.o $(S4LIB) $(LIBULIB) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libdl1.so \
	   -Wl,-rpath-link,$(LIBDIR) -L$(LIBDIR) -ls4 -lulib \
	   -o $@ $(USER_OBJDIR)/pic/dl1lib.o

$(M2DEEP): $(USER_OBJDIR)/pic/m2deep.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2deep.so \
	   -o $@ $^

$(M2DEEP_DECOY): $(USER_OBJDIR)/pic/m2deep_decoy.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2deep.so \
	   -o $@ $^

$(M2DIR): $(USER_OBJDIR)/pic/m2dir.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2dir.so \
	   -o $@ $^

$(M2DIR_DECOY): $(USER_OBJDIR)/pic/m2dir_decoy.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2dir.so \
	   -o $@ $^

$(M2ALT): $(USER_OBJDIR)/pic/m2alt.o $(LIBULIB) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2alt.so \
	   -Wl,-rpath-link,$(LIBDIR) -L$(LIBDIR) -lulib \
	   -o $@ $(USER_OBJDIR)/pic/m2alt.o

$(M2BASE): $(USER_OBJDIR)/pic/m2base.o $(M2DEEP) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -fuse-ld=lld -shared \
	   -Wl,--hash-style=gnu -Wl,-z,relro,-z,now -Wl,-soname,libm2base.so \
	   -Wl,--disable-new-dtags -Wl,-rpath,/lib/m2 \
	   -Wl,-rpath-link,$(LIBDIR)/m2 -L$(LIBDIR)/m2 -lm2deep \
	   -o $@ $(USER_OBJDIR)/pic/m2base.o

$(LDSO): $(USER_OBJDIR)/ldso/entry.o $(USER_OBJDIR)/ldso/dljmp.o $(USER_OBJDIR)/pic/ldso/ldso.o $(USER_OBJDIR)/pic/ulib.o | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) -nostdlib -nostartfiles -fuse-ld=lld -pie \
	   -Wl,--hash-style=sysv -Wl,--dynamic-linker= -o $@ $^

$(MOD_ELFS): $(BUILD)/mod/%.km: $(USER_OBJDIR)/pic/mod/%.o $(USER_OBJDIR)/crt0.o $(LIBULIB) | $(BUILD)
	@mkdir -p $(dir $@)
	@printf "  LD      $(SHORT)\n"
	@$(CC) $(DYNFLAGS) $(DYNLDFLAGS) -L$(LIBDIR) -lulib \
	   -o $@ $(filter-out %.so,$^)

clean:
	@rm -rf $(BUILD)/usero $(BUILD)/user $(BUILD)/mod $(BUILD)/lib
	@echo Done!

-include $(USER_ALL_C:bin/%.c=$(USER_OBJDIR)/static/%.d) \
         $(USER_ALL_C:bin/%.c=$(USER_OBJDIR)/pic/%.d) \
         $(USER_OBJDIR)/ulib.d $(USER_OBJDIR)/pic/ulib.d \
         $(USER_OBJDIR)/pic/s4lib.d \
         $(USER_OBJDIR)/pic/dl1lib.d \
         $(USER_OBJDIR)/pic/ldso/ldso.d \
         $(patsubst lib/tlib/m2%.c,$(USER_OBJDIR)/pic/m2%.d,$(wildcard lib/tlib/m2*.c)) \
         $(patsubst lib/tlib/%.c,$(USER_OBJDIR)/pic/tlib/%.d,$(wildcard lib/tlib/t_*.c)) \
         $(MOD_ALL_C:mod/%.c=$(USER_OBJDIR)/pic/mod/%.d)
