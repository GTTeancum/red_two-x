# Red Two for the original Xbox (nxdk). Build with tools/build_xbox.sh, which first recompiles
# the game's code from your own disc into build/gen (never commit or share that folder).
XBE_TITLE = Red\ Two
GEN_XISO = $(OUTPUT_DIR)/RedTwo.iso
NXDK_CXX = y
OUTPUT_DIR ?= $(CURDIR)/build/out
R2 := $(abspath $(CURDIR)/..)
GEN ?= $(CURDIR)/build/gen
# the sources through a tree of links in build/ (nxdk puts each object next to its source)
SRC ?= $(CURDIR)/build/src

RUNTIME := cpu events threads sjlj vm interp hle_musyx hle_os hle_game codes card_image disc_reader memory_xbox \
           hw/hw hw/gx_fifo
XBOX := platform_xbox diag_xbox screen_xbox printf_xbox mem_xbox math_xbox musyx_dsp_xbox musyx_reverb_xbox height_xbox mesh_xbox scene_xbox thp_xbox gfx_xbox nv2a_tex nv2a_vp nv2a_rc input_xbox audio_xbox settings_xbox stubs_xbox hle_xbox buttons_xbox bloke_xbox synth_xbox geometry_xbox heightray_xbox pose_xbox

SRCS := $(addprefix $(SRC)/runtime/,$(addsuffix .cpp,$(RUNTIME))) \
        $(addprefix $(SRC)/xbox/,$(addsuffix .cpp,$(XBOX))) \
        $(SRC)/xbox/nv2a_kit.c \
        $(SRC)/common/disc_image.cpp \
        $(sort $(wildcard $(GEN)/GSWE64/*.cpp)) $(GEN)/regions.cpp

R2_DEFS := -DR2_XBOX=1 -DR2_NO_FASTMEM=1 -DR2_NO_ZSTD=1 -D_CRT_SECURE_NO_WARNINGS -DNOMINMAX -DR2_COMMIT='"$(or $(R2_COMMIT),unknown)"' $(R2_EXTRA_DEFS)
# -fhosted -fbuiltin: memcpy and friends inline again (nxdk turns builtins off); -fno-strict-overflow: guest
# memory is reached through a biased pointer that wraps (memory_xbox.cpp)
CXXFLAGS += -std=c++20 -O2 -fhosted -fbuiltin -fno-strict-overflow -fno-strict-aliasing -fno-math-errno -ffp-contract=off \
            -Wno-unused-label -Wno-unused-variable -Wno-unused-but-set-variable -Wno-invalid-noreturn \
            -I$(SRC)/runtime -I$(SRC)/xbox -I$(GEN)/GSWE64 $(R2_DEFS)

# The game's code for size: the Pentium III's 16 KiB of code cache and 128 KiB behind it are what it
# waits for most (tools: p3cache in the port's notes).
# (no vectors made of single floats: they are put together in memory, and the processor stalls on that)
$(GEN)/GSWE64/%.obj: CXXFLAGS += -Os -ffunction-sections -fno-slp-vectorize

LDFLAGS += -map:$(CURDIR)/build/main.map
include $(NXDK_DIR)/Makefile
