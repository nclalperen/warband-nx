# Build the lifted game for the host (x86-64 Linux test build).
#   make -C build GEN=~/warband-nx-out/gen OUT=~/warband-nx-out/x86 GAME=~/warband_linux [MODE=fixed|reloc|dyn]
GEN   ?= $(HOME)/warband-nx-out/gen
OUT   ?= $(HOME)/warband-nx-out/x86
GAME  ?= $(HOME)/warband_linux
MODE  ?= fixed
OPT   ?= -O2
RT    := $(abspath $(dir $(lastword $(MAKEFILE_LIST)))/../runtime)
CC    ?= gcc
CFLAGS = $(OPT) -g0 -MMD -MP -fno-strict-aliasing -ffp-contract=off -fno-math-errno -fwrapv -fno-plt \
         -fexceptions -I$(GEN) -I$(RT) -I$(RT)/$(PLAT) -Wno-unused-label
ifeq ($(MODE),fixed)
CFLAGS += -DWN_FIXED
endif
PLAT  ?= linux
ifeq ($(MODE),nxabi)
PLAT  := linuxnx
EXTRA_RT := $(OUT)/rt/wn_nx_libc.o $(OUT)/rt/wn_nx_input.o $(OUT)/rt/wn_nx_pad.o $(OUT)/rt/wn_nx_setup.o $(OUT)/rt/wn_nx_launcher.o $(OUT)/rt/wn_nx_quality.o $(OUT)/rt/wn_nx_post.o $(OUT)/rt/wn_nx_glfilter.o $(OUT)/rt/wn_fmod.o $(OUT)/rt/wn_nx_prof.o $(OUT)/rt/wn_nx_bench.o $(OUT)/rt/wn_nx_diag.o $(OUT)/rt/wn_nx_tour.o \
            $(OUT)/rt/wn_nx_textfocus.o $(OUT)/rt/wn_nx_uinav.o
# SDL2 headers (the host has only the runtime library): libsdl2-dev unpacked here
SDLINC ?= $(HOME)/warband-nx-out/sdl2-x86/usr
CFLAGS += -I$(SDLINC)/include -I$(SDLINC)/include/x86_64-linux-gnu
endif
# nxdkmock: nxabi with GL on the deko3d layer over the hazard-checking deko3d stand-in (tools/dk/mock), no libGL
ifeq ($(MODE),nxdkmock)
PLAT  := linuxnx
DKMOCK := $(RT)/../tools/dk/mock
EXTRA_RT := $(OUT)/rt/wn_nx_libc.o $(OUT)/rt/wn_nx_input.o $(OUT)/rt/wn_nx_pad.o $(OUT)/rt/wn_nx_setup.o $(OUT)/rt/wn_nx_launcher.o $(OUT)/rt/wn_nx_quality.o $(OUT)/rt/wn_nx_post.o $(OUT)/rt/wn_nx_glfilter.o $(OUT)/rt/wn_fmod.o $(OUT)/rt/wn_nx_prof.o $(OUT)/rt/wn_nx_bench.o $(OUT)/rt/wn_nx_diag.o $(OUT)/rt/wn_nx_tour.o \
            $(OUT)/rt/wn_nx_gl.o $(OUT)/rt/wn_nx_gltime.o $(OUT)/rt/dkgl/wn_dkgl.o $(OUT)/rt/dkmock.o $(OUT)/rt/wn_dkmock_glue.o \
            $(OUT)/rt/wn_nx_textfocus.o $(OUT)/rt/wn_nx_uinav.o
SDLINC ?= $(HOME)/warband-nx-out/sdl2-x86/usr
CFLAGS += -I$(SDLINC)/include -I$(SDLINC)/include/x86_64-linux-gnu -DWN_DKMOCK -DWN_DKGL -DDKGL_MOCK -I$(DKMOCK) \
          -I$(HOME)/warband-nx-out -I$(HOME)/warband-nx-out/glad-inc -I$(RT)/nx
endif
# PROBE=6 (any mode): skeleton ticks of rglScene::tick deferred and reordered vs the original (runtime/wn_par_probe6.c)
ifeq ($(PROBE),6)
EXTRA_RT += $(OUT)/rt/wn_par_probe6.o
PROBE_LD := -Wl,--wrap=f_e02f40 -Wl,--wrap=f_e1e420
endif
# PROBE=7 (any x86 mode): object renders of rglScene::render_in_passes deferred and reordered, additions to the
# frame's list in the original order, vs the original (runtime/wn_par_probe7.c)
ifeq ($(PROBE),7)
EXTRA_RT += $(OUT)/rt/wn_par_probe7.o
PROBE_LD := $(foreach f,e01170 dfb900 e26e10 e05120 ddcee0 e26af0,-Wl,--wrap=f_$(f)) -rdynamic \
            $(foreach f,malloc free _Znwm _Znam _ZdlPv _ZdaPv,-Wl,--wrap=$(f))
endif
# PAR_SKEL=1 (any mode): the skeleton ticks of rglScene::tick on several threads (runtime/wn_par_skel.c)
ifeq ($(PAR_SKEL),1)
EXTRA_RT += $(OUT)/rt/wn_par_skel.o
PROBE_LD += -Wl,--wrap=f_e02f40 -Wl,--wrap=f_e1e420 -Wl,--wrap=f_e631d0
endif
# PAR_RENDER=1 (any mode): the object renders of rglScene::render on several threads (runtime/wn_par_render.c)
ifeq ($(PAR_RENDER),1)
EXTRA_RT += $(OUT)/rt/wn_par_render.o
PROBE_LD += $(foreach f,e01170 dfb900 e26e10 e05120 ddcee0 e26af0 f1b0e0 e40eb0 df8580 eb9c70 eb9cb0 e7d630 e14470 e67a40 ddcc50 e35d80 e0d5f0,-Wl,--wrap=f_$(f))
endif
# MOPP_CACHE=1 (any mode): compiled Havok MOPP code kept in files (runtime/wn_mopp_cache.c, WN_MOPP_DIR)
ifeq ($(MOPP_CACHE),1)
EXTRA_RT += $(OUT)/rt/wn_mopp_cache.o
PROBE_LD += -Wl,--wrap=f_120cc00
endif
# PROBE=5 (any mode): callers of setup_frames_dynamic / deform_mesh_Imp (runtime/wn_par_probe5.c)
ifeq ($(PROBE),5)
EXTRA_RT += $(OUT)/rt/wn_par_probe5.o
PROBE_LD := $(foreach f,1095ae0 dfd4f0 e1e420 107df90 1081450 10a43f0 dfb900 e02f40 eaf670 e21b30 10d5220 fbfe10 e15620 e1a930 e20ab0 e0dd10 dfe6a0 e3cb10 10f16d0 10f2070 10ef220 10cbaa0 10c6710 10a8870 126ee80 10dbbd0 10d4870 fefed0 1014ce0,-Wl,--wrap=f_$(f))
endif
ifeq ($(MODE),a64)
# AArch64 Linux build with the Switch ABI shims, run under qemu-user (tools/a64/run.sh)
CC    := aarch64-linux-gnu-gcc
CXX   := aarch64-linux-gnu-g++
PLAT  := linuxnx
CFLAGS += -DWN_DYNIMG -DWN_NX_STUBS -march=armv8-a+crc+crypto
EXTRA_RT := $(OUT)/rt/wn_nx_libc.o $(OUT)/rt/wn_nx_stubs.o $(OUT)/rt/wn_nx_input.o $(OUT)/rt/wn_nx_pad.o $(OUT)/rt/wn_nx_setup.o $(OUT)/rt/wn_nx_launcher.o $(OUT)/rt/wn_nx_quality.o $(OUT)/rt/wn_nx_post.o $(OUT)/rt/wn_nx_glfilter.o $(OUT)/rt/wn_fmod.o $(OUT)/rt/wn_nx_prof.o $(OUT)/rt/wn_nx_bench.o $(OUT)/rt/wn_nx_diag.o $(OUT)/rt/wn_nx_tour.o
endif
ifeq ($(MODE),dyn)
CFLAGS += -DWN_DYNIMG
endif
ifeq ($(MODE),diff)
CFLAGS += -DWN_FIXED -DWN_GUESTPTR -DWN_DIFF
# PROBE=1: stage C reorder probe (runtime/wn_par_probe.c)
ifeq ($(PROBE),1)
EXTRA_RT += $(OUT)/rt/wn_par_probe.o
PROBE_LD := -Wl,--wrap=f_dfd4f0 -Wl,--wrap=f_e1e420
endif
ifeq ($(PROBE),4)
EXTRA_RT += $(OUT)/rt/wn_par_probe4.o
PROBE_LD := $(foreach f,fbfe10 10cbaa0 10d5220,-Wl,--wrap=f_$(f))
endif
ifeq ($(PROBE),3)
EXTRA_RT += $(OUT)/rt/wn_par_probe3.o
PROBE_LD := $(foreach f,fbfe10 10d5220 10768b0 fefed0 ef2710 e02f40,-Wl,--wrap=f_$(f))
endif
ifeq ($(PROBE),2)
EXTRA_RT += $(OUT)/rt/wn_par_probe2.o
PROBE_LD := $(foreach f,fbfe10 10d5220 10768b0 fefed0 ef2710 e02f40,-Wl,--wrap=f_$(f))
endif
endif
GENSRC := $(sort $(wildcard $(GEN)/*.c))
GENXX  := $(sort $(wildcard $(GEN)/*.cc))
GENOBJ := $(patsubst $(GEN)/%.c,$(OUT)/gen/%.o,$(GENSRC)) $(patsubst $(GEN)/%.cc,$(OUT)/gen/%.o,$(GENXX))
RTOBJ  := $(OUT)/rt/wn_eh.o $(OUT)/rt/wn_main.o $(OUT)/rt/wn_shims.o $(OUT)/rt/wn_native.o $(OUT)/rt/wn_native_sort.o $(OUT)/rt/wn_split.o $(OUT)/rt/wn_thunk_x86_64.o $(OUT)/rt/wn_diff.o $(OUT)/rt/wn_callorig_x86_64.o
PROBE_LD += -Wl,--wrap=f_e35690      # the render records' stable sort natively (runtime/wn_native_sort.c)
ifeq ($(MODE),a64)
RTOBJ  := $(OUT)/rt/wn_eh.o $(OUT)/rt/wn_main.o $(OUT)/rt/wn_shims.o $(OUT)/rt/wn_native.o $(OUT)/rt/wn_thunk_aarch64.o $(OUT)/rt/wn_fstream_x86.o
LIBS   := -lGL -lGLEW -lSDL2 -lstdc++ -lm -lpthread
else
LIBDIR := /usr/lib/x86_64-linux-gnu
LIBS   := $(if $(filter nxdkmock,$(MODE)),,$(LIBDIR)/libGL.so.1 $(GAME)/libGLEW.so.2.1) $(LIBDIR)/libSDL2-2.0.so.0 $(LIBDIR)/libcurl-gnutls.so.4 \
          $(if $(filter nxabi nxdkmock,$(MODE)),,$(GAME)/libfmodex64.so) $(GAME)/libsteam_api.so -lstdc++ -lm -lpthread
endif

all: $(OUT)/wb_lifted

# ASAN=1: AddressSanitizer (use after free, overflows), OPT=-O1 recommended
ifeq ($(ASAN),1)
CFLAGS   += -fsanitize=address -fno-omit-frame-pointer
PROBE_LD += -fsanitize=address
endif
# TSAN=1: ThreadSanitizer (data races between threads, e.g. of PAR_RENDER), OPT=-O1 recommended
ifeq ($(TSAN),1)
CFLAGS   += -fsanitize=thread
PROBE_LD += -fsanitize=thread
endif

# PAR_FB=1 (any mode): fill_buffers' record loop on several cores (runtime/wn_par_fb.c; tools/par/fbpar.py must
# have run on the generated code: it inserts the hooks and writes $(GEN)/wn_fb_body.inc)
ifeq ($(PAR_FB),1)
CFLAGS   += -DWN_PAR_FB
EXTRA_RT += $(OUT)/rt/wn_par_fb.o
endif

# PAR=1: Agent::tick2 of all agents on several threads (runtime/wn_par_tick2.c)
ifeq ($(PAR),1)
EXTRA_RT += $(OUT)/rt/wn_par_tick2.o
PROBE_LD := $(foreach f,fbfe10 10d5220 10768b0 fefed0 ef2710 e02f40 e23170 1096ff0 \
              126bde0 e5dc00 10cdba0 e5d160 10b7680 10b61a0 fef880 e5d970 e5cb90 10b78b0 10d0200 131aad0 e9eb00 e67f20 \
              f36070 10cbaa0 e5d4d0,-Wl,--wrap=f_$(f))
endif

$(OUT)/wb_lifted: $(GENOBJ) $(RTOBJ) $(EXTRA_RT)
	$(CC) -o $@ $^ $(LIBS) -ldl -Wl,-rpath,$(GAME) -Wl,--no-as-needed $(PROBE_LD)

$(OUT)/gen/%.o: $(GEN)/%.c $(GEN)/wn_decls.h $(RT)/wn_rt.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) $(GENFLAGS) -c $< -o $@

CXX   ?= g++
$(OUT)/gen/%.o: $(GEN)/%.cc $(GEN)/wn_decls.h $(RT)/wn_rt.h
	@mkdir -p $(dir $@)
	$(CXX) $(CFLAGS) $(GENFLAGS) -fpermissive -w -c $< -o $@

$(OUT)/rt/%.o: $(RT)/%.cc
	@mkdir -p $(dir $@)
	$(CXX) $(CFLAGS) -c $< -o $@

$(OUT)/rt/%.o: $(RT)/%.c $(GEN)/wn_decls.h $(RT)/wn_rt.h $(RT)/wn_host.h
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/rt/%.o: $(RT)/nx/%.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/rt/dkmock.o: $(RT)/../tools/dk/mock/dkmock.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/rt/wn_dkmock_glue.o: $(RT)/linuxnx/wn_dkmock_glue.c
	@mkdir -p $(dir $@)
	$(CC) $(CFLAGS) -c $< -o $@

$(OUT)/rt/wn_thunk_aarch64.o: $(RT)/nx/wn_thunk_aarch64.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

$(OUT)/rt/%.o: $(RT)/%.S
	@mkdir -p $(dir $@)
	$(CC) -c $< -o $@

clean:
	rm -rf $(OUT)
.PHONY: all clean

# header dependencies (-MMD)
-include $(wildcard $(OUT)/gen/*.d $(OUT)/rt/*.d)
