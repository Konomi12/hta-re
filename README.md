# hta-re — Hard Truck Apocalypse / Ex Machina: Vulkan renderer, mod loader, reverse engineering

**English summary.** A community project that modernizes *Hard Truck Apocalypse* (Ex Machina, Targem 2005)
on Linux without touching the game logic:

- **Vulkan renderer** (`vk/host/hta_vk`): the game's Direct3D 9 calls are streamed from the game process
  (Wine/Proton) into a native 64-bit Vulkan program and rendered in its own window — matches the original
  D3D9 image within ~1/255 per pixel, ~240+ FPS on an RTX 5080.
- **FSR 1 upscaling** (AMD FidelityFX, MIT) and **DLSS / DLAA** (NVIDIA, when built with the SDK) with
  render-scale presets, **F1 settings menu** (upscaler, quality, sharpness, VSync, fullscreen, FPS limit).
  DLSS gets sub-pixel camera jitter and per-object motion vectors (every vertex shader also runs with the
  previous frame's constants of the same draw; camera reprojection from depth fills the rest), RCAS
  sharpening, and the game's own full-screen post-processing reads an output-resolution copy;
  post-processing and the whole HUD are drawn after DLSS at output resolution.
- **Volumetric fog and sun shafts** (F1 menu, strength 0..10, default 4; shafts need ray query, without it
  only the height fog is drawn).
- **HD textures**: your own upscaled copies of the game's textures (made locally with `tools/texupscale.sh`;
  none are distributed) are loaded in the background and swapped in; F1 menu, on by default.
- **Colour grading** of the 3D scene (not the HUD): natural (default), warm, cool, or your own 3D `.cube`
  table; F1 menu, strength 0..10.
- **Ray-traced sun shadows and ambient occlusion** (Vulkan ray query, no vendor SDK; needs a GPU with ray
  query), switched on in the F1 menu ("Ray tracing": off / shadows / shadows + AO, with their strengths;
  off by default). Leaves and other alpha-tested geometry cast soft shadows.
- **Input from the Vulkan window** (keyboard, mouse captured automatically while driving and released in menus, F10 to override) with the **game's own
  cursor**, and **gamepad support** (SDL3): RT/LT throttle/brake, left stick steering, right stick aim/camera
  (and the menu cursor), RB/LB weapons (RB clicks in menus), A all weapons, X hand brake, Y camera, B/Start
  Esc, Back book, D-pad map/inventory/quests/pick up, L3 horn, R3 reload, Guide = settings menu.
- **Mod loader**: `game/mods/<name>/data/...` overrides any game file (missions, scripts, textures, models).
- Tools: `.gam` → glTF model converter, D3D9 shader bytecode → GLSL translator, Ghidra scripts, notes.

**No game files are included.** You need your own copy (Steam/GOG).

### Quick start (Linux)
Requirements: Vulkan driver, `umu-run` (umu-launcher), `python3` with `pefile`, `glslc` (shaderc), SDL3,
`rsync`. Building from source also needs `i686-w64-mingw32-gcc` and `gcc`.

```bash
tools/install_game.sh "/path/to/Hard Truck Apocalypse"   # makes a modded copy in ./game (original untouched)
tools/play_vulkan.sh                                      # game + Vulkan window; F1 = settings, F10 = release/capture the mouse
```
Set `PROTONPATH` (or put it in `local.env`) to choose the Proton build; default is the latest GE-Proton.

**DLSS** is not in the release binary (the NVIDIA NGX library is proprietary and cannot be linked into a
GPL-3.0 binary we distribute). To enable it locally: clone https://github.com/NVIDIA/DLSS into
`ext/dl/dlss` (NVIDIA license applies) and run `make -C vk/host` — the Makefile picks the SDK up
automatically; then choose DLSS in the F1 menu (quality "Native" = DLAA).

License: GPL-3.0 (see `LICENSE`). Third party: AMD FidelityFX FSR 1 headers (MIT, `vk/third_party/fsr1`).
This project is not affiliated with Targem, Buka or 1C.

---

## Opis po polsku

Projekt odtwarzania i unowocześniania silnika gry *Hard Truck Apocalypse* (Targem, 2005,
wersja Steam v1.03). Repozytorium **nie zawiera żadnych plików gry** — do działania potrzebna
jest własna kopia (Steam/GOG).

## Struktura

| Ścieżka | Co to jest |
|---|---|
| `ROZPOZNANIE.md` | analiza plików wykonywalnych i danych |
| `RAPORT_2026-12-03.md` | raport z nocnej sesji |
| `docs/formats/gam.md` | format modeli `.gam` |
| `notes/` | mapy interfejsów (IRenderer), listy klas/źródeł, liczniki wywołań |
| `tools/ecbnt.py` | czytnik kontenera `ecbnt,t` (`.gam`, `.tile`) |
| `tools/gam2gltf.py` | konwerter modeli `.gam` → glTF (`.glb`) z teksturami PNG |
| `tools/render_glb.py` | podgląd `.glb` przez Blendera (headless) |
| `tools/annotate_vtable.py` | opis metod vtable na podstawie dekompilacji Ghidry |
| `tools/run_game.sh`, `tools/to_gameplay.sh` | uruchamianie kopii roboczej gry pod Protonem z automatycznym sterowaniem |
| `proxy/` | DLL-e pośredniczące: `dxrender9.dll` (log, zrzuty, sterowanie, widescreen), `input_di8.dll` (wstrzykiwanie wejścia) |
| `docs/MODDING.md` | **jak modować**: loader `mods/`, gdzie są misje, skrypty, modele; plan raytracingu |
| `proxy/htamod.c`, `tools/add_import.py` | loader modów (nakładka `mods/<mod>/data` na `data/`) |
| `docs/VULKAN_RENDERER.md` | **architektura renderera Vulkan** (remaster, RT), pomiary i etapy |
| `tools/dxso2glsl.py` | tłumacz shaderów D3D9 (SM1.1–2.0) → GLSL/SPIR-V Vulkan |
| `vk/` | kod renderera Vulkan (na razie testy) |
| `ghidra/scripts/` | skrypty Ghidry: eksport dekompilacji, tworzenie funkcji z vtable/adresów |

Katalogi lokalne (poza gitem): `game/` (kopia robocza gry), `ext/` (Ghidra 12.2 + JDK 25),
`ghidra/proj/` (projekt Ghidry), `decomp/` (24,5 tys. zdekompilowanych funkcji), `prefix/` (prefiks Wine), `out/`.

## Szybki start

```bash
# konwersja modelu
.venv/bin/python tools/gam2gltf.py game/data/models/vehicles/ural/cab01.gam out/cab01.glb --tex-dir textures

# zbudowanie DLL-i pośredniczących (MinGW i686)
cd proxy && python3 gen_thunks.py rnd 347 > thunks.S && \
  i686-w64-mingw32-gcc -O2 -shared -static-libgcc -o dxrender9.dll dxrender9_proxy.c thunks.S dxrender9.def -Wl,--enable-stdcall-fixup && \
  i686-w64-mingw32-gcc -O2 -shared -static-libgcc -o input_di8.dll input_di8_proxy.c input_di8.def

# gra bez udziału człowieka aż do pierwszego poziomu, zrzut w klatce 16000
tools/to_gameplay.sh 200 16000
```

Instalacja proxy w kopii roboczej: oryginały jako `dxrender9_orig.dll` / `input_di8_orig.dll`,
proxy pod oryginalnymi nazwami, plus `irenderer_vtable.tsv` obok `hta.exe`.

### Zmienne środowiskowe proxy

| Zmienna | Działanie |
|---|---|
| `HTA_CAPTURE="300,900"` | zrzut bufora ramki (BMP) w podanych klatkach |
| `HTA_KEYS="300:0x1c"` | naciśnięcie klawisza (kod DirectInput) w klatce |
| `HTA_CURSOR="2500:838:223"` | pozycja kursora (WM_MOUSEMOVE) w klatce |
| `HTA_MOUSE="2600:0:0:1"` | ruch myszy dx, dy i maska przycisków (DirectInput) |
| `HTA_WIDESCREEN=0` | wyłącza poprawkę Hor+ |
| `HTA_DEVICE_CENSUS=1` | spis metod `IDirect3DDevice9` (`device_counts.tsv`) i zrzut shaderów (`shader_dump/`) |

## Zasady

- Nie commitujemy plików gry ani surowego wyjścia dekompilatora.
- Kod piszemy od nowa na podstawie analizy działania gry.
