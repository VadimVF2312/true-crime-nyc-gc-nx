#---------------------------------------------------------------------------------
# Сборка .nro для Nintendo Switch (devkitA64 + libnx).
#   make -C platform/switch -j8
# Результат: platform/switch/TrueCrimeNYC-GC.nro
#---------------------------------------------------------------------------------
ifeq ($(strip $(DEVKITPRO)),)
$(error "Задайте DEVKITPRO (например export DEVKITPRO=/opt/devkitpro)")
endif

TOPDIR ?= $(CURDIR)
include $(DEVKITPRO)/libnx/switch_rules

ROOT        := $(abspath $(CURDIR)/../..)
TARGET      := TrueCrimeNYC-GC
BUILD       := build
SOURCES     := . ../common ../../runtime/src ../../generated
INCLUDES    := ../../runtime/include ../../generated ../../third_party/gl

APP_TITLE   := True Crime NYC (GC recomp)
APP_AUTHOR  := homebrew
APP_VERSION := 0.1.0

ARCH     := -march=armv8-a+crc+crypto -mtune=cortex-a57 -mtp=soft -fPIE
CFLAGS   := -g -O2 -ffunction-sections -fwrapv -fno-strict-aliasing -w $(ARCH) $(DEFINES) $(INCLUDE) -D__SWITCH__
CXXFLAGS := $(CFLAGS) -fno-rtti -fno-exceptions
ASFLAGS  := -g $(ARCH)
LDFLAGS   = -specs=$(DEVKITPRO)/libnx/switch.specs -g $(ARCH) -Wl,-Map,$(notdir $*.map)
LIBS     := -lEGL -lglapi -ldrm_nouveau -lnx -lm
LIBDIRS  := $(PORTLIBS) $(LIBNX)

ifneq ($(BUILD),$(notdir $(CURDIR)))
export OUTPUT   := $(CURDIR)/$(TARGET)
export TOPDIR   := $(CURDIR)
export VPATH    := $(foreach dir,$(SOURCES),$(CURDIR)/$(dir))
export DEPSDIR  := $(CURDIR)/$(BUILD)
CFILES          := $(foreach dir,$(SOURCES),$(notdir $(wildcard $(dir)/*.c)))
export OFILES   := $(CFILES:.c=.o)
export INCLUDE  := $(foreach dir,$(INCLUDES),-I$(CURDIR)/$(dir)) $(foreach dir,$(LIBDIRS),-I$(dir)/include) -I$(CURDIR)/$(BUILD)
export LIBPATHS := $(foreach dir,$(LIBDIRS),-L$(dir)/lib)
export LD       := $(CXX)      # mesa написана на C++
export APP_TITLE APP_AUTHOR APP_VERSION
# своя иконка (JPEG 256x256), иначе стандартная из libnx
APP_ICON := $(firstword $(wildcard $(CURDIR)/icon.jpg) $(LIBNX)/default_icon.jpg)
export NROFLAGS += --icon=$(APP_ICON) --nacp=$(CURDIR)/$(TARGET).nacp

.PHONY: $(BUILD) clean all
all: $(BUILD)
$(BUILD):
	@[ -d $@ ] || mkdir -p $@
	@$(MAKE) --no-print-directory -C $(BUILD) -f $(CURDIR)/Makefile
clean:
	@rm -fr $(BUILD) $(TARGET).nro $(TARGET).nacp $(TARGET).elf
else
DEPENDS := $(OFILES:.o=.d)
all: $(OUTPUT).nro
$(OUTPUT).nro: $(OUTPUT).elf $(OUTPUT).nacp
$(OUTPUT).elf: $(OFILES)
gx_raster.o: gx_kernel.h gx_gl.h
-include $(DEPENDS)
endif
