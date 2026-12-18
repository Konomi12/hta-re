# Renderer Vulkan — architektura remastera

## Co wiemy (pomiary z 3.12.2026)

| Fakt | Źródło |
|---|---|
| `dxrender9.dll` to cienka warstwa nad D3D9: uchwyty buforów, deklaracje wierzchołków, stałe shaderów, stany, tekstury DDS | dekompilacja `IRenderer` (347 metod), `notes/irenderer_methods.md` |
| Gra (z wbudowanym D3DX) używa **56 z 119 metod** `IDirect3DDevice9` | `HTA_DEVICE_CENSUS=1` → `notes/d3d9_device_usage.md` |
| W menu + pierwszej misji tworzy **85 shaderów**: 44× vs_1_1, 28× ps_1_1, 7× vs_2_0, 6× ps_2_0 | zrzut bytecode z `CreateVertexShader/CreatePixelShader` |
| Część rysowania idzie przez fixed-function (UI, proste obiekty): `SetTransform`, `SetLight`, `SetMaterial`, `SetTextureStageState` | spis metod |
| Proces 32-bitowy pod Protonem dostaje Vulkan 1.4 na RTX 5080, **ale bez** `VK_KHR_ray_query` / `VK_KHR_ray_tracing_pipeline` | `vk/tests/vkprobe.c` (i686) |
| Proces 64-bitowy (Proton i natywnie) ma oba rozszerzenia RT | `vkprobe64.exe`, `vulkaninfo` |

Wniosek: **raytracing wymaga renderera w procesie 64-bitowym**, a gra (`hta.exe`) jest 32-bitowa,
dopóki nie przepiszemy jej kodu na natywny 64-bit.

## Architektura

```
 hta.exe (32-bit, Wine)                          hta-vk (64-bit, natywny Linux)
 ┌───────────────────────────┐                   ┌──────────────────────────────────┐
 │ logika gry                │                   │ okno SDL3 + Vulkan 1.4           │
 │ IRenderer ──► shim D3D9   │  ring buffer w    │ dekoder strumienia poleceń       │
 │ (nasz d3d9 / dxrender9)   │══ pamięci dzielonej ═► zasoby: bufory, tekstury, PSO  │
 │ serializuje wywołania     │  (/dev/shm)       │ shadery: SPIR-V z dxso2glsl      │
 └───────────────────────────┘                   │   + podmiany remasterowe (GLSL)  │
                                                 │ rasteryzacja ➜ potem RT (ray query│
                                                 │ cienie/odbicia/GI), upscaling    │
                                                 └──────────────────────────────────┘
```

Dlaczego osobny proces:
- RT dostępny tylko w 64 bitach (pomiar powyżej);
- renderer jest od razu natywnym programem linuksowym — ten sam kod zostanie, gdy logika gry
  przejdzie na natywny 64-bit (wtedy strumień poleceń zamienia się na zwykłe wywołania);
- awaria renderera nie zabiera gry, łatwe nagrywanie/odtwarzanie strumienia (testy regresji
  bez uruchamiania gry, porównania klatek).

Pamięć dzielona: Wine mapuje `CreateFileMapping` na pliku `Z:\dev\shm\hta-vk` przez `mmap`,
więc natywny proces widzi te same strony. Synchronizacja: atomowe wskaźniki ring buffera
(+ krótki spin/`Sleep(0)` po stronie gry, futex po stronie hosta).

## Etapy

1. **Fundament (zrobione)**: spis metod D3D9, zrzut shaderów, tłumacz `tools/dxso2glsl.py`
   (D3D9 SM1.1–2.0 bytecode → GLSL Vulkan; wszystkie 85 shaderów przechodzą walidację
   `glslangValidator`), test Vulkana w procesie 32/64-bit.
2. **Shim + strumień poleceń**: własny `d3d9.dll` dla `dxrender9_orig.dll` implementujący
   56 używanych metod jako serializację do ring buffera (zasoby: kopie danych przy
   `Unlock`/`UpdateSurface`).
3. **Host `hta-vk` — rasteryzacja 1:1**: odtworzenie stanów D3D9 jako dynamiczny stan Vulkana
   + cache pipeline'ów, emulacja fixed-function jednym uber-shaderem, formaty DXT bezpośrednio
   (BC1–3). Cel: obraz identyczny z D3D9 (porównanie zrzutów automatem `to_gameplay.sh`).
4. **Zastąpienie `dxrender9.dll`** własną implementacją `IRenderer` (wyżej niż D3D9: wiemy,
   co jest terenem, modelem, UI, cieniem) — tu wchodzą funkcje remastera.
5. **Remaster**: shadery PBR pisane od nowa (podmieniane po nazwie pliku `.fx`, więc modowalne
   przez `mods/`), RT przez ray query (cienie, odbicia, AO/GI), HDR, upscaling, skalowanie UI.

## Stan etapu 2–3 (strumień + host)

- `proxy/stream.c`: `HTA_STREAM="pierwsza:ile"` nagrywa klatki do `game/hta_stream.bin`:
  migawka całego stanu urządzenia na starcie, zasoby wysyłane leniwie przy pierwszym użyciu
  (bufory, tekstury z poziomami mip, shadery, deklaracje, powierzchnie RT), ponowna wysyłka po
  `Lock` (bufory dynamiczne), `StretchRect`.
- `vk/host/hta_vk.c`: natywny host Vulkan 1.3 (dynamic rendering, synchronization2):
  odtwarza strumień offscreen i zapisuje klatki (`vk_frame_*.ppm`); pipeline cache po stanie
  blendingu/formacie celu, stany dynamiczne (cull, depth, topologia, stride), samplery z
  `SetSamplerState`, formaty DXT1/3/5 natywnie (BC1–3), render targety i `StretchRect`,
  alpha test + mgła w push constants.
- `tools/stream_info.py`: statystyki strumienia.

```bash
HTA_STREAM=16000:3 tools/to_gameplay.sh 230 16001      # nagranie 3 klatek z misji
make -C vk/host && vk/host/hta_vk game/hta_stream.bin out/vkframes .
```

**Wynik po poprawkach (3.12.2026):** średnia różnica względem dokładnego obrazu D3D9 z tej samej
klatki **0,9/255** (HUD i niebo ~0); test: `tools/vk_regress.sh` (CPU + walidacja, próg 2,0).
Naprawione: `TFACTOR` w emulacji fixed-function, `expp`/`logp` w vs_1_1, kierunek korekty
środka piksela D3D9 (+0,5 px), zasiew render targetów, reset viewportu przy `SetRenderTarget`.

Poprzedni wynik (przed poprawkami): pierwsza klatka misji odtworzona w całości przez Vulkan (wszystkie
~1240 draw calli, render targety, postprocess, HUD) — `docs/img/vulkan_vs_d3d9_016001.png`
(góra D3D9, dół Vulkan). Do poprawy: lekka mgiełka/rozjaśnienie terenu, ostrość tekstur
ziemi (filtrowanie), przygaszony tekst UI.

**Bezpieczeństwo:** host domyślnie NIE używa karty głównej. Testy uruchamiamy na CPU:

```bash
VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json HTA_VK_DEVICE=cpu HTA_VK_VALIDATE=1 \
  vk/host/hta_vk game/hta_stream.bin out/vkcpu .
```

Wcześniejsza wersja zawiesiła RTX 5080 (render area większy niż obraz docelowy) — stąd limity
czasu, `robustBufferAccess`, przycinanie obszarów i wybór urządzenia.

### Okno na żywo (3.12.2026)

```bash
tools/play_vulkan.sh                         # gra + okno Vulkana na RTX
HTA_VK_DEVICE=integrated tools/play_vulkan.sh # na zintegrowanym GPU
```

Gra pisze strumień do `/dev/shm/hta_vk_ring`, host rysuje go w oknie SDL3. Zmierzone: ~61 kl./s
(vsync) przy ~1800 draw callach na Intel UHD 770; **~156 kl./s na RTX 5080** (MAILBOX), bez Xid.
Gra nie wyprzedza okna o więcej niż 2 klatki (jak limit kolejki klatek w D3D) - bez tego
pierścień 256 MB pozwalał grze uciec o sekundy do przodu. Gra działa bez fokusu
(proxy przechwytuje `WM_ACTIVATEAPP`/`WM_ACTIVATE`/`WM_KILLFOCUS`; `HTA_KEEP_ACTIVE=0` wyłącza).
Bufory dynamiczne idą jako zapisy przy `Unlock` (bez odczytu z GPU); haki zasobów nigdy nie
czekają na blokadę nagrywarki. Podgląd klatki: `HTA_VK_SNAP=<co ile klatek>` → `out/live_*.ppm`.

### Tylko okno Vulkana + sterowanie (3.12.2026)

- W trybie na żywo gra **nie rysuje już w D3D9**: draw calle, `Clear` i `StretchRect` są
  nagrywane, ale nie trafiają do urządzenia; okno D3D9 jest przesuwane poza ekran.
  `HTA_D3D9_DRAW=1` przywraca podwójne rysowanie (do porównań).
- Wejście z okna Vulkana idzie do gry kolejką w nagłówku pierścienia (`ring_input`):
  klawisze → kody DirectInput (wstrzykiwane do kolejki `input_di8`), kursor → `WM_MOUSEMOVE`
  w pikselach gry (z uwzględnieniem czarnych pasów), przyciski/ruch/kółko → akumulatory myszy
  DirectInput. Mysz jest **przechwytywana automatycznie** (tryb względny, zablokowana w oknie),
  gdy gra ukrywa kursor Windows (`ShowCursor` z user32, przechwycony przez htamod i wysłany
  rekordem `ST_MOUSE_MODE`) — jazda, przerywniki; w menu/dialogach, przy otwartym F1 i bez
  fokusu okna jest zwykłym kursorem. **F10** ręcznie zwalnia / przechwytuje do następnej zmiany.
- Test bez człowieka: `HTA_VK_INPUT_SCRIPT="klatka:typ:a:b,..."` — tą drogą automat przeszedł
  z menu do misji r1m1.
- Kursor gry to sprzętowy kursor D3D9 (`SetCursorProperties`) — na razie w oknie Vulkana
  widać kursor systemowy.

### Wektory ruchu dla DLSS (3.12.2026)

- Każdy vertex shader (tłumaczony i `ffp.vert`) liczy pozycję dwa razy: ze stałymi bieżącej
  klatki i ze stałymi **tego samego draw calla z poprzedniej klatki** (binding 11). Fragment
  zapisuje różnicę w pikselach do drugiego załącznika `g_mv` (RG16F).
- Draw call rozpoznawany jest po kluczu (shader, VB/IB, offset, zakres); powtórzenia w jednej
  klatce (kilka kopii tej samej siatki) rozróżnia kolejność.
- Brak dopasowania lub piksele bez geometrii (wartość 60000 w `g_mv`) → ruch kamery
  rekonstruowany z głębi (`dlss_mv.comp`). Półprzezroczyste rysowanie bez zapisu głębi
  nie nadpisuje ruchu za sobą.
- **Post-processing gry po DLSS**: gra kopiuje cały back buffer (`StretchRect`) do tekstury
  w rozdzielczości renderowania i rysuje ją z powrotem na pełnym ekranie — to wyrzucało detal
  z DLSS (obraz jak z bilinearnego powiększenia). Taka tekstura dostaje kopię w rozdzielczości
  wyjściowej (`obj_t.hi`), której używają rysowania w tej klatce.
- Po DLSS idzie RCAS (z FSR 1) z ostrością z menu F1 — DLSS 3+ sam nie wyostrza.
- Testy DLSS na nagraniu (RTX): `HTA_VK_DLSSTEST=<skala>` + `HTA_VK_DLSSQ=<jakość>`,
  `HTA_VK_REPEAT=n` (powtórz ostatnią klatkę), `HTA_VK_MVCAM=1` (tylko kamera),
  `HTA_DLSS_SHARP=0..10`, `HTA_VK_MVDUMP=1`; wynik w `dlss_<klatka>.ppm`.
- Test bez DLSS: `HTA_VK_MVTEST=1` (z ruchem obiektów) / `=2` (tylko kamera) zapisuje
  `mv_<klatka>.ppm` (128 = brak ruchu, 8 poziomów na piksel; czerwony x, zielony y).

### Przycięcia przy wczytywaniu (3.12.2026)

- Przyczyna: każdy poziom mip tekstury był wysyłany osobnym command bufferem z czekaniem na GPU
  (~0,7 ms), a każda aktualizacja vertex buffera alokowała nową pamięć — przy wczytywaniu
  setek tekstur dawało to zatrzymania 0,5–1 s.
- Teraz: dane tekstur idą przez pierścień staging (128 MB na klatkę) i kopie są nagrywane
  w command bufferze klatki; bufor nieużyty jeszcze w tej klatce jest nadpisywany w miejscu;
  ponowne `DEF_TEX` nie robi `vkDeviceWaitIdle`.
- W logu hosta `hitch: ...` opisuje każdą klatkę > 50 ms (shadery, pipeline'y, najdroższe rekordy).

### Ray tracing — fundamenty (etap 1 z `docs/RT_PLAN.md`)

- `init_vulkan()` włącza `VK_KHR_acceleration_structure`, `VK_KHR_ray_query`,
  `VK_KHR_deferred_host_operations` i `bufferDeviceAddress`, gdy urządzenie ma komplet
  (`g_rt_supported`).
- `scene_end()` — wspólny punkt „scena 3D gotowa” (pierwsze rysowanie `rhw` po rysowaniach
  z testem głębi, awaryjnie `end_frame()`): najpierw RT, potem DLSS (`dlss_point()`).
- Tryb RT to ustawienie `g_set.rt` (menu F1, etap 5), a `HTA_VK_RT` je nadpisuje (testy). Log `rt:`
  pokazuje P, View, zgodność `View*P` z `c0..c3` i słońce.
- `HTA_VK_RTDEBUG=1` (replay): `rtdbg_<klatka>.ppm` (`z_view` z bufora głębi, skala log,
  czarne = blisko) i `.pfm` z tymi samymi wartościami jako float.

### Ray tracing — przechwytywanie geometrii (etap 2)

- Vertex shadery (tłumaczone, sufiks cache `_r1`, i `ffp.vert`) zapisują `out_pos` bieżącej
  klatki do `g_rt_pos` (binding 12; push constant `rt` = pierwszy slot / pierwszy
  `gl_VertexIndex` / liczba slotów, z kontrolą zakresu). Przy RT wyłączonym `rt.x = -1`,
  a binding wskazuje mały bufor zastępczy; obraz jest bajt w bajt jak przed zmianą.
- CPU buduje listę trójkątów każdego rysowania z kopii RAM bufora indeksów (listy, paski,
  wachlarze; indeksy względem pierwszego slotu) i opis geometrii `g_rt_geoms`; w `scene_end()`
  kopia indeksów i bariera dla compute / budowy AS (`g_rt_ready`).
- W RT: nieprzezroczysta geometria sceny z testem i zapisem głębi. Poza RT: wycinanki
  (liście, płoty z dziurami) i rysowania tylko-głębia (kryteria w `docs/RT_PLAN.md`).
- `HTA_VK_RTDEBUG=2` (replay): `rt_points.comp` rzutuje punkty trójkątów z powrotem na klatkę →
  `rtpts_<klatka>.ppm` (zielone na powierzchni, bladoczerwone zasłonięte, magenta przed głębią).

### Ray tracing — BLAS/TLAS i test widoczności (etap 3)

- `scene_end()` → `rt_build()`: `rt_xform.comp` (do przestrzeni widoku), jeden BLAS i TLAS
  budowane od nowa co klatkę (`PREFER_FAST_BUILD`), na RTX 5080 ok. 0,4 ms przy ~100 tys. trójkątów.
- `HTA_VK_RTDEBUG=3` (replay): `rt_vis.comp` puszcza promień na piksel i porównuje z głębią →
  `rtvis_<klatka>.ppm` (zielone zgodne, magenta promień bliżej, czerwone mija, żółte zgodne na
  wycinance, niebieskie ściana tylko-głębia). Wyniki i kryteria: `docs/RT_PLAN.md`.
- Czasy GPU (zapytania timestamp) są w linii `rt: frame N: AS ...` logu replayu.

### Ray tracing — cienie od słońca (etap 4)

- `rt_shadows()` po zbudowaniu TLAS i przed DLSS: `rt_shadow.comp` przyciemnia w buforze `color`
  piksele, z których promień do słońca w coś trafia (przez kopię w obrazie RGBA8).
- Siła: `rt_shadow` 0..10 (domyślnie 5 → 0,5), nadpisywana przez `HTA_VK_RT_SHADOW`.
- `HTA_VK_RTDEBUG=4` (replay): `rtmask_<klatka>.ppm` (białe oświetlone, czarne w cieniu, szare
  odwrócone od słońca, niebieskie niebo, żółte trafienie bez przyciemnienia).
- Szczegóły, liczby i ograniczenia: `docs/RT_PLAN.md`.

### Ray tracing — ambient occlusion (etap 7, `rt=2`)

- Trzy przebiegi po cieniach, przed DLSS: `rt_ao.comp` (1 promień na piksel, półsfera
  kosinusowa wokół normalnej z głębi, 2 jednostki ≈ 2 m, zanik przy 100–150),
  `rt_ao_accum.comp` (historia 24 klatek wzdłuż wektorów ruchu, odrzucanie po głębi),
  `rt_ao_apply.comp` (blur 5×5 po głębi i normalnej, przyciemnienie `color`).
- Wektory ruchu są liczone także bez DLSS (`mv_finish()` — wydzielone z `dlss_point()`).
- Siła: menu „Sila AO”, `rt_ao=` w cfg (domyślnie 6), `HTA_VK_RT_AO=0..10`. `HTA_VK_RTDEBUG=5` zapisuje maskę
  (`rtao_<klatka>.ppm/.pfm`).

### Ray tracing — wycinanki w cieniach (etap 6)

- Alpha-testowane rysowania (drzewa, wiatrak) idą do drugiego BLAS bez flagi `OPAQUE`
  (maska `0x02`). Vertex shader (sufiks cache `_r2`) zapisuje dla nich też UV (binding 13);
  numer zestawu `texcoord` wynika z `.meta` pixel shadera (`atc`).
- Cienie: liście nie blokują światła binarnie, tylko je przepuszczają częściowo —
  `transmittance()` w `rt_common.glsl` mnoży `1 - pokrycie` kolejnych kart (alfa z rozmytego mipa,
  ok. 48 tekseli na teksturę, `smoothstep(ref ± 0,25)`), do 64 kandydatów. Nieprzezroczysta
  geometria dalej blokuje całkowicie.
- Cienie z wycinanek są słabsze (0,4 siły cieni, `HTA_VK_RT_FOLIAGE=0..10`) i zanikają tam,
  gdzie piksel już jest ciemny (jasność 0,20–0,40), bo gra ma wypalone cienie pod drzewami.
- Test widoczności (`HTA_VK_RTDEBUG=3`) nadal robi twardy alpha-test z poziomu 0.
- Wycinanki rzucają cienie, ale ich nie przyjmują.

### Ray tracing — menu, konfiguracja, statystyki (etap 5)

- Menu F1: „Ray tracing: wyl. / cienie / cienie + AO” (bez ray query: „niedostepny”),
  „Sila cieni: N / 10” i „Sila AO: N / 10”. `game/hta_vk.cfg`: `rt=` (domyślnie 0),
  `rt_shadow=`, `rt_ao=`. Na sprzęcie bez ray query `rt=1`
  zostaje w pliku, tylko nie działa. Zmiana działa od następnej klatki; bufory i pipeline'y RT
  powstają przy pierwszym włączeniu i zostają.
- Env (testy) ma pierwszeństwo przed cfg: `HTA_VK_RT`, `HTA_VK_RT_SHADOW`; `HTA_NO_RT=1` udaje
  urządzenie bez ray query.
- Linia `live: frame ...` ma na końcu `ray tracing X ms/frame (GPU)` (budowa AS + cienie, średnia
  z klatek z RT; znaczniki czasu czytane po fence klatki, bez czekania).
- Test menu bez gry: `HTA_VK_CFG=1` (replay czyta `<repo_root>/game/hta_vk.cfg` i zapisuje do niego -
  wskaż kopię) i `HTA_VK_MENUTEST="<klatka>:<U|D|L|R|C...>,..."` → `menu_<klatka>.ppm`.

### Mgła i promienie słońca (FX1 z `docs/FX_PLAN.md`)

- `scene_end()`, po cieniach/AO, przed DLSS, na `color`; z DLSS i bez. `fx_fog.comp` (pół szerokości
  i wysokości) → `fx_fog_accum.comp` (historia po wektorach ruchu, odrzucanie po głębi, do 16 klatek)
  → `fx_fog_apply.comp` (pełna rozdzielczość, próbkowanie z wagami po głębi). HUD jest rysowany później.
- Dwa składniki: **mgła** (analityczna, wysokościowa + stała, bez promieni) i **snopy** (osobny marsz
  16 kroków do 70 jednostek, `rayQuery` do słońca z przepuszczalnością wycinanek z mipa; promienie tylko
  tam, gdzie faza do słońca jest istotna).
- TLAS jest budowany także przy `rt=0`, gdy mgła jest włączona. Bez ray query: sama mgła
  (`fx_fog_nort.spv`).
- Menu F1 „Mgla/promienie: N / 10”, `fog=` w `game/hta_vk.cfg` (domyślnie 4, w replayu 0),
  `HTA_VK_FOG=0..10` nadpisuje. 0 = obraz bajt w bajt jak bez efektu.

### Korekcja kolorów (FX2 z `docs/FX_PLAN.md`)

- `scene_end()`, po mgle, przed DLSS: tylko scena 3D, bez HUD. `fx_grade.comp` próbkuje tablicę 3D 32³
  (A2B10G10R10, wartości sRGB) liczoną na CPU w `grade_lut()`; siła jest wmieszana w tablicę. Zmiana
  stylu lub siły = nowy obraz, stary przez `image_retire()`.
- Menu F1 „Kolory” i „Sila kolorow”, `grade=` (0 oryginal, 1 naturalny, 2 cieply, 3 chlodny, 4 wlasny)
  i `grade_str=` w `game/hta_vk.cfg` (w grze domyślnie `naturalny` 5, w replayu wyłączone).
  `HTA_VK_GRADE` (numer lub nazwa), `HTA_VK_GRADE_STR` nadpisują.
- `wlasny`: `game/mods/<mod>/lut.cube` (pierwszy mod w kolejności `modlist.txt` / alfabetycznej),
  inaczej `out/lut.cube`; 3D `.cube` do 65³, czytany raz po starcie. Bez pliku stylu nie ma w menu.

### Tekstury HD (FX3b z `docs/FX_PLAN.md`)

- Po wgraniu poziomu 0 tekstury 2D host kopiuje go do kolejki wątku tła (`vk/host/hdtex.c`, bez
  wywołań Vulkana): hash jak w `tools/texdump.py`, `game/mods/<mod>/textures_hd/<hash>.png`, potem
  `out/texrep/hd/<hash>.png` (wykluczenia z `out/texrep/exclude.txt`), odczyt libpng i mipmapy na CPU.
- Główny wątek na początku klatki (przed pierwszym rysowaniem) tworzy obraz RGBA8 i kopiuje do niego
  w buforze komend klatki, do 24 MB na klatkę. Do tego czasu rysowany jest oryginał. Nowe wgranie,
  redefinicja i usunięcie tekstury odrzucają zamiennik (`image_retire()`).
- Menu F1 „Tekstury HD *”, `hdtex=` (w grze domyślnie 1, zmiana po restarcie; w replayu wyłączone).
  `HTA_VK_HDTEX=0/1` nadpisuje, limit pamięci `HTA_VK_HDTEX_MB` (3072). `HTA_VK_HDSYNC=1` (testy)
  czeka na wątek, więc obraz nie zależy od czasu; `HTA_VK_HDLOG=1` wypisuje hash każdej tekstury.
- `HTA_VK_TEXDUMP=1`: tekstury bez zamiennika trafiają do `out/texrep/src/` i `manifest.tsv`.

### Ray tracing — poprawki po teście na zapisie „bledy rt” (r1m1)

- **Rysowania z mieszaniem alfa i zapisem głębi** (paski drogi, łaty na terenie; w zapisie ok. 11 %
  rysowań sceny) są w osobnym BLAS „odbiorców” (`MASK_RECV`): przyjmują cień i AO, ale ich nie
  rzucają. Jako zwykłe nieprzezroczyste dawały rząd czarnych plam wzdłuż dróg; samo usunięcie ich
  z RT kasowało cień ciężarówki (to one są widoczną nawierzchnią). Przewody rysowane z mieszaniem nie
  rzucają już cienia.
- **Wycinanki stojące wolno** (kępy, liście, płoty; z zapisem głębi) przyjmują cień z normalną „góra
  świata”, a wycinanki bliżej niż 1,5 jednostki ich nie cieniują. Wycinanka leżąca na powierzchni
  (emblemat na drzwiach) jest oświetlana jak ta powierzchnia. Trawa rysowana bez zapisu głębi ciemnieje
  razem z ziemią — bez zmian.
- **Dal**: cienie od słońca zanikają między 120 a 220 jednostkami, a przejście przy kątach stycznych
  poszerza się z odległością (0,15 → 0,45). Wcześniej duże trójkąty gór wpadały w cień całymi płatami.
- BLAS budowane są po kolei z barierami (jednoczesna budowa z 9c35d01 cofnięta z ostrożności po
  awarii Xid 69, patrz niżej).
- `tools/load_save.sh <slot> <sekundy> [klatki]` wczytuje zapis bez udziału człowieka.

### Zmierzch i noc („porblem ze swiatlem”, zapis r1m1)

- O zmierzchu gra ustawia swoje słońce na horyzoncie (kierunek (-0,71, 0, -0,71)). Snopy z mgły rysowały
  wtedy jasne kliny na budynkach, wyblakłe pojazdy i ciemne postrzępione plamy, narastające przez ok.
  sekundę po wczytaniu lub obrocie kamery („wybuch światła”). Winna była tylko mgła ze snopami.
- `rt_day_of()`: wysokość słońca 3°..17° → 0..1. Skaluje cienie RT od słońca, światło słońca w mgle,
  poświatę i snopy; siłę stylów kolorów do 30 % (w krokach 0,05), bo krzywa kontrastu przyciemniała
  zmierzch o 8,6 %. AO i sama mgła zostają.
- Zmiana kierunku słońca musi utrzymać się 8 klatek; potem efekty wygasają ze starym kierunkiem i
  pojawiają się z nowym (po 60 klatek). Snopy po przerwie (wczytanie, menu) też narastają przez 60 klatek.

### Awaria Xid 69 na pierwszej klatce z RT — analiza (etap X)

- **Sygnatura**: `Class ce97 Offset 0fe8`. W plikach klas sterownika (`/usr/src/nvidia-*/…/cl9097.h`, `clc597.h`)
  `0x0fe8` to `SET_ZT_FORMAT` — metoda ustawiająca **format celu głębi** przy `vkCmdBeginRendering`. Błąd
  klasy (ErrorCode 5, wartość spoza listy formatów Z) oznacza, że sterownik dostał jako głębię obraz o złym
  formacie (kolorowy) albo zniszczony, zawieszony przez przestarzały widok. Punkt kontrolny „HD textures
  uploaded" jest zgodny: pierwsze `BeginRendering` w klatce jest zaraz po nim. Nie jest to więc błąd AS/BLAS ani
  RT (te przebiegi są później w buforze).
- **Wykryte zagrożenia** (każde usunięte):
  1. *Ponowne użycie adresu powierzchni.* Proxy nigdy nie widzi zwolnienia powierzchni samodzielnej
     (render target/głębia; `hook_rel_surf` nie jest używany) i `send_surface()` opisywał powierzchnię raz.
     Gdy gra zwolniła np. kolorową 256×256 i dostała pod tym adresem głębię 512×512 (pierwsze klatki
     rozgrywki tworzą ich kilka), host dalej miał stary obraz: kolorowy obraz jako głębia (symulacja:
     61 błędów walidacji `VUID-VkRenderingInfo-pDepthAttachment-06088` na starym hoście, 0 na nowym).
     Teraz proxy porównuje opis (rozmiar, format, użycie, kontener) przy każdym użyciu i wysyła
     `ST_DEF_SURFACE` ponownie; host przy zmianie wycofuje obraz i widok (`surface_retire`) i pisze
     `surface … redefined`. W 13 przebiegach na żywo ten komunikat pojawił się w 8 (po razie) — zawsze przy
     powierzchni 640×354 ze zmienioną teksturą-kontenerem (klatki 4397–9247), czyli widok `att_view` starego,
     już zniszczonego obrazu faktycznie zostawał w użyciu. Dodatkowo `color_target()`/`depth_target()` same
     sprawdzają aspekt obrazu (kolorowy jako głębia lub odwrotnie → log i nowy obraz), a widok atrybutu
     pamięta numer seryjny obrazu tekstury.
  2. *Uchwyt Vulkana użyty ponownie po zniszczeniu*: widoki głębi hosta (`g_depth_view`, `g_pts_depth_view`)
     były zapamiętane po uchwycie obrazu; nowy obraz mógł dostać ten sam uchwyt. Teraz klucz to numer seryjny
     (`image_t.serial`).
  3. *Natychmiastowe niszczenie*: `rt_as_reserve()` (BLAS/TLAS), `rt_scratch()` i przepełnione kubełki puli
     buforów (`pool_put`, 512 sztuk — przy ładowaniu poziomu) niszczyły zasoby, których mogła jeszcze używać
     nagrywana klatka. Idą teraz przez listę martwych (`buffer_retire`, `dead_t` ma `VkBuffer` i
     `VkAccelerationStructureKHR`).
  4. `tex_level()` przy pełnym buforze staging robił osobny submit, który wykonywał się **przed** zmianą
     layoutu nagraną w klatce dla nowego obrazu (i był przez nią odrzucany). Zapis idzie teraz do bufora
     komend klatki z własnym buforem staging na liście martwych.
- **Sprawdzone i bez zarzutu**: klatki są czekane w całości przed `begin_frame` (jeden bufor komend klatki,
  `begin_once`/`end_once` czekają na własnym fence), AS nie jest używana w nagrywanej klatce przed
  `rt_build()`, zestawy deskryptorów TLAS i bufory są zapisywane przed użyciem, `hd_apply` mieści się w
  `c[16]` (≤12 poziomów) i w buforze 24 MB.
- **Wynik**: na starym i nowym hoście w tej sesji awaria się **nie odtworzyła** (12/12 bez Xid na hoście z
  HEAD, więc nie udało się udowodnić przyczyny przebiegiem „przed" — przy częstości 2/9 szansa na 12 czystych
  przebiegów to ok. 5 %); zagrożenie z punktu 1 pokazano walidacją na zmutowanym strumieniu (`out/…`
  `start_stream`, `SET_DS` na powierzchnię kolorową). Po zmianach: 13/13 przebiegów na żywo bez Xid (z
  nowym proxy) i 10/10 ze starym proxy i nowym hostem; `vk_regress.sh`, `vk_rt_check.sh` PASS, DLSS z RT
  wyłączonym bajt w bajt jak przed zmianą (`HTA_VK_DLSSTEST`, 5 plików).
- Pozostałe ryzyko: proxy nadal nie zgłasza zwolnienia powierzchni samodzielnych; nowy obiekt innego rodzaju
  (np. tekstura) pod adresem dawnej powierzchni samodzielnej nie dostałby opisu — wymaga osobnej poprawki
  w `send_tex`/`send_vb`.

### Awaria Xid 69 na pierwszej klatce z RT (9c35d01, na żywo) — wcześniejsze ustalenia


- Jeden raz: `VK_ERROR_DEVICE_LOST` w klatce 1365, punkty kontrolne tylko „frame begin”, Class ce97,
  offset 0fe8 — ta sama sygnatura co dwie awarie sprzed 9c35d01. **Przyczyny nie ustalono**: nie
  odtworzyła się; walidacja (rdzeń, synchronizacja, GPU-assisted) na lavapipe, w replayu na RTX i na
  żywo nie pokazała błędu w RT.
- Walidacja na żywo znalazła dwie brakujące bariery spoza RT (czyszczenie → blit obrazu okna;
  kolejne `StretchRect` do tego samego celu) — poprawione. Czy któraś wywołała Xid, nie wiadomo.
- Do tego: powrót do budowy BLAS po kolei i gęstsze punkty kontrolne. Po zmianach 4/4 przebiegi na
  żywo bez Xid.
- Test: `tools/vk_rt_check.sh` (przejście menu → scena i rozgrywka z RT pod walidacją na lavapipe;
  nie obejmuje DLSS ani okna).

### Diagnostyka awarii GPU

- `VK_NV_device_diagnostic_checkpoints` (jeśli jest): znaczniki w buforach komend — początek
  klatki, co 10 rysowań, wgrywanie tekstur HD, StretchRect, kroki `scene_end` (wektory ruchu, RT: BLAS/TLAS/cienie/AO, DLSS, RCAS),
  post-processing, FSR, prezentacja. Znacznik niesie numer klatki i szczegół.
- Gdy fence nie kończy się w 2 s (+3 s) albo przyjdzie `VK_ERROR_DEVICE_LOST`, host wypisuje
  `hta-vk: GPU FAILURE ...`, ostatnie znaczniki każdego etapu potoku i (`VK_EXT_device_fault`)
  opis błędu od sterownika, po czym kończy proces. `HTA_NO_DIAG=1` wyłącza oba rozszerzenia.
- `robustImageAccess` włączone: dostęp do obrazu poza zakresem jest nieszkodliwy.

Diagnostyka hosta: `HTA_VK_FLAT=1` (geometria jednolitym kolorem), `HTA_VK_NOCULL=1`.

## Narzędzia

| Plik | Rola |
|---|---|
| `proxy/dxrender9_proxy.c` + `dev_thunks.S` | `HTA_DEVICE_CENSUS=1`: licznik metod urządzenia + zrzut shaderów do `shader_dump/` |
| `tools/d3d9_names.py` | nazwy 119 metod `IDirect3DDevice9` |
| `tools/dxso2glsl.py` | tłumacz shaderów; `--all game/shader_dump out/glsl` + JSON z interfejsem (wejścia, samplery, stałe) |
| `vk/tests/vkprobe.c` | test Vulkana/RT w procesie pod Protonem |
