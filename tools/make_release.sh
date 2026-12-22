#!/bin/bash
# Build a binary release: dist/hta-vk-<version>-linux-x86_64.tar.gz (no game files inside).
set -e
. "$(dirname "$0")/common.sh"
VER=${1:-v0.1.0}
cd "$HTA_REPO"
proxy/build.sh >/dev/null 2>&1 || true   # also installs into game/ when present
( cd proxy && python3 gen_thunks.py rnd 347 > thunks.S && python3 gen_dev_thunks.py 119 > dev_thunks.S )
# release binary without NVIDIA code (GPL-3.0 cannot link the proprietary NGX library);
# DLSS: download the SDK into ext/dl/dlss and run `make -C vk/host` yourself
make -s -C vk/host shaders
rm -f vk/host/hta_vk vk/host/dlss.o
make -s -C vk/host hta_vk DLSS_SDK=/nonexistent
D=dist/hta-vk-$VER
rm -rf "$D" && mkdir -p "$D"/{tools,proxy,notes,out,vk/host,vk/third_party/fsr1}
cp LICENSE README.md "$D/"
cp tools/{common.sh,install_game.sh,play_vulkan.sh,prefix_setup.py,apply_render_scale.py,add_import.py,dxso2glsl.py,texdump.py,texupscale.sh} "$D/tools/"
cp proxy/{dxrender9.dll,input_di8.dll,htamod.dll} "$D/proxy/"
cp notes/irenderer_vtable.tsv "$D/notes/"
for f in $(sed -n 's/^SPV = //p' vk/host/Makefile); do cp "vk/host/$f" "$D/out/"; done   # every shader the host loads (RT, fog, grading, DLSS MVs)
cp vk/host/hta_vk vk/host/texclass.tsv "$D/vk/host/"
cp vk/third_party/fsr1/LICENSE.txt "$D/vk/third_party/fsr1/"
make -s -C vk/host hta_vk >/dev/null 2>&1 || true   # rebuild the local DLSS-enabled binary
tar -C dist -czf "dist/hta-vk-$VER-linux-x86_64.tar.gz" "hta-vk-$VER"
ls -la "dist/hta-vk-$VER-linux-x86_64.tar.gz"
