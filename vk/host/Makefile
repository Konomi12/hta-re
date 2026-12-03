CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
FSR = ../third_party/fsr1
hta_vk: hta_vk.c fsr_con.c stream.h ring.h
	$(CC) $(CFLAGS) -o $@ hta_vk.c fsr_con.c -I$(FSR) -lvulkan -lSDL3 -lm
clean:
	rm -f hta_vk

SPV = ../../out/ffp.vert.spv ../../out/ffp.frag.spv ../../out/flat.spv ../../out/fsr_easu.spv ../../out/fsr_rcas.spv
shaders: $(SPV)
../../out/%.spv: %
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/flat.spv: flat.frag
	glslc --target-env=vulkan1.3 -o $@ $<

../../out/fsr_easu.spv: fsr_easu.comp
	glslc --target-env=vulkan1.3 -I$(FSR) -o $@ $<
../../out/fsr_rcas.spv: fsr_rcas.comp
	glslc --target-env=vulkan1.3 -I$(FSR) -o $@ $<
