CFLAGS ?= -O2 -g -Wall -Wextra -Wno-unused-parameter -Wno-missing-field-initializers
hta_vk: hta_vk.c stream.h ring.h
	$(CC) $(CFLAGS) -o $@ hta_vk.c -lvulkan -lSDL3
clean:
	rm -f hta_vk

SPV = ../../out/ffp.vert.spv ../../out/ffp.frag.spv ../../out/flat.spv
shaders: $(SPV)
../../out/%.spv: %
	glslc --target-env=vulkan1.3 -o $@ $<
../../out/flat.spv: flat.frag
	glslc --target-env=vulkan1.3 -o $@ $<
