COMPILER_PREFIX := riscv-none-elf
MARCH_OPT := -march=rv32imac_zicsr
KDF_ROUNDS ?= 100000
LOCKED_SECTORS ?= 16777216
OPTIM_OPTS = -O3

ifeq ($(KDF_ROUNDS),100000)
KDF_MODE := 100K
else ifeq ($(KDF_ROUNDS),600000)
KDF_MODE := 600K
else
$(error KDF_ROUNDS must be 100000 or 600000)
endif

BUILD_DIR := build/XTS_$(KDF_MODE)
PROJECT := $(BUILD_DIR)/Phantomdrive_MSC
BSP := wch-ch56x-bsp
SRC_DIRS := $(BSP)/rvmsis $(BSP)/drv $(BSP)/board $(BSP)/usb/usb_devbulk src third_party/fatfs
vpath %.c $(SRC_DIRS)

DEFINES := -DMSC_DEVICE -DKDF_ROUNDS=$(KDF_ROUNDS)U -DLOCKED_SECTORS=$(LOCKED_SECTORS)UL
DRIVERS := CH56x_bsp.c CH56x_clk.c CH56x_ecdc.c CH56x_flash.c CH56x_gpio.c CH56x_sys.c
ifeq ($(UART),1)
DEFINES += -DDEBUG=1
DRIVERS += CH56x_debug_log.c CH56x_uart.c
endif

SOURCES := core_riscv.c $(DRIVERS) hydrausb3_v1.c \
           CH56x_usb20_devbulk.c CH56x_usb_devbulk_desc_cmd.c \
           $(notdir $(wildcard src/*.c)) ff.c ffunicode.c
OBJS := $(addprefix $(BUILD_DIR)/,$(SOURCES:.c=.o) startup_CH56x.o)

CC := $(COMPILER_PREFIX)-gcc
BASE_OPTS := $(MARCH_OPT) -mabi=ilp32 -msmall-data-limit=8 $(OPTIM_OPTS) \
             -fmessage-length=0 -fsigned-char -ffunction-sections -fdata-sections -Werror=attributes
C_OPTS := $(BASE_OPTS) $(DEBUG) $(DEFINES) $(addprefix -I,$(SRC_DIRS)) -std=gnu99 -MMD -MP
LD_OPTS := -T src/link.ld -nostartfiles -Wl,--gc-sections,--print-memory-usage,-Map,$(PROJECT).map \
           --specs=nano.specs --specs=nosys.specs

.PHONY: all secondary-outputs flash clean
all: secondary-outputs
secondary-outputs: $(addprefix $(PROJECT).,elf hex bin lst siz map)

$(BUILD_DIR):
	mkdir -p "$@"

# Rebuild when flags or the source list change, including switches back to earlier settings.
CONFIG := $(BUILD_DIR)/.config
SETTINGS := $(CC) $(C_OPTS) $(LD_OPTS) $(LIBS) $(SOURCES)
ifneq ($(file <$(CONFIG)),$(SETTINGS))
.PHONY: $(CONFIG)
endif
$(CONFIG): | $(BUILD_DIR)
	@printf '%s\n' '$(SETTINGS)' > "$@"

$(BUILD_DIR)/%.o: %.c $(CONFIG) Makefile
	$(CC) $(C_OPTS) -c "$<" -o "$@"

$(BUILD_DIR)/startup_CH56x.o: $(BSP)/startup/startup_CH56x.S $(CONFIG) Makefile
	$(CC) $(C_OPTS) -x assembler -c "$<" -o "$@"

$(PROJECT).elf $(PROJECT).map &: $(OBJS) src/link.ld
	$(CC) $(BASE_OPTS) $(LD_OPTS) -o "$(PROJECT).elf" $(OBJS) $(LIBS)

$(PROJECT).hex: $(PROJECT).elf
	$(COMPILER_PREFIX)-objcopy -O ihex "$<" "$@"

$(PROJECT).bin: $(PROJECT).elf
	$(COMPILER_PREFIX)-objcopy -O binary "$<" "$@"

$(PROJECT).lst: $(PROJECT).elf
	$(COMPILER_PREFIX)-objdump --source --all-headers --demangle --line-numbers --wide "$<" > "$@"

$(PROJECT).siz: $(PROJECT).elf
	$(COMPILER_PREFIX)-size --format=berkeley "$<" > "$@"
	@cat "$@"

flash: all
	sudo ./wch-ch56x-isp/wch-ch56x-isp -d=off
	sudo ./wch-ch56x-isp/wch-ch56x-isp -f "$(PROJECT).bin"

clean:
	rm -rf ./build

-include $(OBJS:.o=.d)
