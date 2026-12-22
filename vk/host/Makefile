CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
FSR = ../third_party/fsr1
# cut-out textures per frame (same value as RT_MAX_TEXTURES in hta_vk.c)
RT_MAX_TEXTURES = 1024
# NVIDIA DLSS SDK (not in the repo, NVIDIA license): https://github.com/NVIDIA/DLSS -> ext/dl/dlss
DLSS_SDK ?= ../../ext/dl/dlss
ifneq ($(wildcard $(DLSS_SDK)/lib/Linux_x86_64/libnvsdk_ngx.a),)
DLSS_OBJ = dlss.o
DLSS_LIBS = $(DLSS_SDK)/lib/Linux_x86_64/libnvsdk_ngx.a -lstdc++ -ldl
DLSS_SO = ../../out/ngx/libnvidia-ngx-dlss.so.310.9.16
else
DLSS_OBJ = dlss_stub.o
endif
dlss.o: dlss.cpp
	$(CXX) -O2 -c -I$(DLSS_SDK)/include -o $@ $<
dlss_stub.o: dlss_stub.c
	$(CC) -O2 -c -o $@ $<
../../out/ngx/libnvidia-ngx-dlss.so.310.9.16:
	mkdir -p ../../out/ngx && cp $(DLSS_SDK)/lib/Linux_x86_64/rel/libnvidia-ngx-dlss.so.310.9.16 $@
hta_vk: hta_vk.c fx_flora.h fx_air.h look_params.h fsr_con.c hdtex.c hdtex.h stream.h ring.h $(DLSS_OBJ) $(DLSS_SO)
	$(CC) $(CFLAGS) -o $@ hta_vk.c fsr_con.c hdtex.c $(DLSS_OBJ) -I$(FSR) -lvulkan -lSDL3 -lm -lpng16 -lpthread $(DLSS_LIBS)
clean:
	rm -f hta_vk

SPV = ../../out/ffp.vert.spv ../../out/ffp.frag.spv ../../out/flat.spv ../../out/fsr_easu.spv ../../out/fsr_rcas.spv ../../out/dlss_mv.spv ../../out/rt_points.spv ../../out/rt_xform.spv ../../out/rt_vis.spv ../../out/rt_shadow.spv ../../out/rt_ao.spv ../../out/rt_ao_accum.spv ../../out/rt_ao_apply.spv ../../out/fx_fog.spv ../../out/fx_fog_nort.spv ../../out/fx_fog_accum.spv ../../out/fx_fog_apply.spv ../../out/fx_grade.spv ../../out/fx_headlight.spv ../../out/fx_headlight_nort.spv ../../out/fx_sky.spv ../../out/fx_sky_nort.spv ../../out/fx_grass_gen.spv ../../out/grass.vert.spv ../../out/grass.frag.spv ../../out/grass_mask.vert.spv ../../out/grass_mask.frag.spv ../../out/flora.vert.spv ../../out/flora.frag.spv ../../out/flora_shade.vert.spv ../../out/flora_shade.frag.spv ../../out/air.vert.spv ../../out/air.frag.spv
shaders: $(SPV)
../../out/%.spv: %
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/flat.spv: flat.frag
	glslc --target-env=vulkan1.3 -o $@ $<

../../out/fsr_easu.spv: fsr_easu.comp
	glslc --target-env=vulkan1.3 -I$(FSR) -o $@ $<
../../out/fsr_rcas.spv: fsr_rcas.comp
	glslc --target-env=vulkan1.3 -I$(FSR) -o $@ $<
../../out/dlss_mv.spv: dlss_mv.comp
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/rt_points.spv: rt_points.comp
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/rt_xform.spv: rt_xform.comp
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/rt_vis.spv: rt_vis.comp rt_common.glsl
	glslc --target-env=vulkan1.3 -DRT_MAX_TEXTURES=$(RT_MAX_TEXTURES) -O -o $@ $<
../../out/rt_shadow.spv: rt_shadow.comp rt_common.glsl rt_depth.glsl
	glslc --target-env=vulkan1.3 -DRT_MAX_TEXTURES=$(RT_MAX_TEXTURES) -O -o $@ $<
../../out/rt_ao.spv: rt_ao.comp rt_common.glsl rt_depth.glsl
	glslc --target-env=vulkan1.3 -DRT_MAX_TEXTURES=$(RT_MAX_TEXTURES) -O -o $@ $<
../../out/rt_ao_accum.spv: rt_ao_accum.comp
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/rt_ao_apply.spv: rt_ao_apply.comp
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/fx_fog.spv: fx_fog.comp fx_fog.glsl fx_sky.glsl rt_depth.glsl rt_common.glsl
	glslc --target-env=vulkan1.3 -DRT_MAX_TEXTURES=$(RT_MAX_TEXTURES) -O -o $@ $<
../../out/fx_fog_nort.spv: fx_fog.comp fx_fog.glsl fx_sky.glsl rt_depth.glsl
	glslc --target-env=vulkan1.3 -DNO_RT -O -o $@ $<
../../out/fx_fog_accum.spv: fx_fog_accum.comp
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/fx_fog_apply.spv: fx_fog_apply.comp fx_fog.glsl fx_sky.glsl rt_depth.glsl
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/fx_grade.spv: fx_grade.comp
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/fx_headlight.spv: fx_headlight.comp rt_depth.glsl rt_common.glsl
	glslc --target-env=vulkan1.3 -DRT_MAX_TEXTURES=$(RT_MAX_TEXTURES) -O -o $@ $<
../../out/fx_headlight_nort.spv: fx_headlight.comp rt_depth.glsl
	glslc --target-env=vulkan1.3 -DNO_RT -O -o $@ $<
../../out/fx_sky.spv: fx_sky.comp fx_sky.glsl rt_depth.glsl
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/fx_sky_nort.spv: fx_sky.comp rt_depth.glsl
	glslc --target-env=vulkan1.3 -DNO_RT -O -o $@ $<
../../out/fx_grass_gen.spv: fx_grass_gen.comp
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/grass.vert.spv: grass.vert
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/grass.frag.spv: grass.frag
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/grass_mask.vert.spv: grass_mask.vert
	glslc --target-env=vulkan1.3 -O -o $@ $<
../../out/grass_mask.frag.spv: grass_mask.frag
	glslc --target-env=vulkan1.3 -O -o $@ $<

../../out/flora%.spv: flora% flora_common.glsl
	glslc --target-env=vulkan1.3 -O -o $@ $<

../../out/air%.spv: air%
	glslc --target-env=vulkan1.3 -O -o $@ $<
