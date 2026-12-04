# Ray tracing w hta-vk — plan wdrożenia

Plan dla osoby/modelu, który będzie implementował RT etapami. Każdy etap ma: cel, pliki,
konkretne kroki, kryterium „gotowe” (liczba albo test) i rzeczy, których **nie wolno** ruszać.
Etapy robimy po kolei; po każdym przegląd + test na RTX przez prowadzącego, dopiero potem następny.

Przeczytaj najpierw: `docs/VULKAN_RENDERER.md` (architektura, wektory ruchu, DLSS, uploady),
`vk/host/hta_vk.c` (cały host), `tools/dxso2glsl.py` (tłumacz shaderów).

---

## 0. Zasady bezpieczeństwa (obowiązkowe przy każdym etapie)

Na tym komputerze błąd w renderowaniu na GPU już raz zawiesił cały system (Xid 109). Dlatego:

1. **Każda zmiana najpierw na lavapipe z walidacją.** lavapipe obsługuje
   `VK_KHR_acceleration_structure` i `VK_KHR_ray_query` (sprawdzone). Przykład:
   ```bash
   VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/lvp_icd.json HTA_VK_DEVICE=cpu HTA_VK_VALIDATE=1 \
     HTA_VK_RT=1 vk/host/hta_vk game/hta_stream.bin out/rt_test . > out/rt_test.log 2>&1
   grep -c "Validation Error" out/rt_test.log   # musi być 0
   ```
2. **RTX dopiero po czystej walidacji** i najpierw na replayu (nie na żywej grze):
   `VK_ICD_FILENAMES=/usr/share/vulkan/icd.d/nvidia_icd.json HTA_VK_DEVICE=discrete ...`.
   Po teście: `journalctl -k -b | grep -c Xid` nie może wzrosnąć.
3. Pętle w shaderach (`rayQueryProceedEXT`, pętle po próbkach) zawsze z limitem iteracji.
   Nigdy nie traceuj po TLAS, który w tej klatce nie został poprawnie zbudowany (flaga `g_rt_ready`).
4. Wszystkie bufory per klatka mają twarde limity (wierzchołki, indeksy, geometrie). Rysowanie, które
   się nie mieści, jest pomijane w RT (licznik w logu), nigdy nie pisze poza bufor.
5. **Nie zabijaj gry użytkownika**: przed testami na żywo `pgrep -x hta.exe` musi być pusty.
   Testy na żywo zmieniają `game/hta_vk.cfg` i `game/data/config.cfg` — zrób kopię i przywróć.
6. `tools/vk_regress.sh` musi dawać **PASS** po każdym etapie (RT domyślnie wyłączony →
   obraz identyczny jak dziś, ~0,89/255).

## 1. Fakty o grze i hoście, na których opiera się plan

- **Geometria jest transformowana w vertex shaderach D3D9** (stałe `c0..c3` = WVP itp.), a nie na
  CPU. Na hoście nie mamy pozycji w przestrzeni świata — mamy tylko to, co policzy vertex shader.
- Każdy przetłumaczony vertex shader (`dxso2glsl.py`) liczy `out_pos` (clip space D3D, **przed**
  przesunięciem o pół piksela i jitterem DLSS) w funkcji `vs_body()`; `main()` może wywołać ją
  dwa razy (wektory ruchu: najpierw ze stałymi poprzedniej klatki, potem bieżącymi).
  Fixed-function: `ffp.vert`, pozycja w `gl_Position` przed `gl_Position.xy += vk.hp.xy * ...`.
- **Projekcja** kamery (SetTransform PROJ, gdy celem jest back buffer; `g_cam_proj`) jest
  perspektywiczna z nieskończonym far: wiersz-wektor D3D, `P[2][3] = 1` → `clip.w = z_view`,
  `P[3][2] = -1` (near = 1). Z clip space da się więc odzyskać przestrzeń widoku samą macierzą P:
  `z = w`, `x = (clip.x - P20*w) / P00`, `y = (clip.y - P21*w) / P11` (P20/P21 ≈ 0, sprawdzić).
- **Słońce**: gra ustawia światło 0 jako kierunkowe (D3DLIGHT9 type 3) — `lights9[0].dir`
  w przestrzeni świata, np. (-0.5, -0.707, -0.5). Do przestrzeni widoku potrzebna jest macierz
  View (`g_cam_view`). Uwaga: rekonstrukcja ruchu kamery z `g_cam_view/g_cam_proj` była
  niedokładna (do ~2 px) — **View trzeba zweryfikować w etapie 1** (patrz niżej).
- Prymitywy w scenie: listy trójkątów (typ 4), **paski** (5, bardzo dużo) i wachlarze (6).
  BLAS przyjmuje tylko listy trójkątów → paski/wachlarze konwertujemy na listy.
- Indeksy: host trzyma kopię RAM każdego bufora (`obj_t.cpu`, `cpu_cap`), więc indeksy da się
  czytać na CPU bez dotykania pamięci GPU. `ST_DRAW_INDEXED`: primtype, base vertex (i32),
  min index, num vertices, start index, prim count (`process_record_`, wywołanie `draw()`).
- **Koniec sceny 3D** (przed HUD i post-processingiem gry) wykrywamy dziś tylko w trybie
  wektorów ruchu: pierwsze rysowanie `rhw` (`ffp_v == 2`) na back buffer po rysowaniach
  z testem głębi (`g_scene_depth_draws`) → `dlss_point()`. Fallback w `end_frame()`.
- Głębia sceny: `depth_target(main_ds)`, format `D32_SFLOAT_S8_UINT`, ma już `SAMPLED`;
  widok samej głębi tworzy `dlss_point()` (`g_depth_view`).
- Push constants grafiki: fragment 0..80, vertex 80..96 (`vec4 hp`: xy = pół piksela + jitter,
  zw = skala wektorów ruchu). Layout `playout` jest wspólny dla wszystkich pipeline'ów.
- Cache shaderów: `out/shadercache/<vs|ps>_<hash>_m1.spv` — **zmiana generatora wymaga zmiany
  sufiksu** (`_m1` → `_r1` w `def_shader()`), inaczej zostaną stare SPIR-V.
- Testowe nagrania: `game/hta_stream.bin` (regresja, 2560×1418, klatki 16000–16002, jazda),
  `out/pan_stream/` (1280×720, 150 klatek, przelot kamery), `out/drive_stream/` (1280×720,
  120 klatek). `HTA_VK_REPEAT=n` powtarza ostatnią klatkę n razy.

## 2. Architektura RT (decyzje — nie zmieniać bez uzgodnienia)

- **Ray query w przebiegach compute**, bez pipeline'u ray tracingu (`VK_KHR_ray_query`,
  `VK_KHR_acceleration_structure`, `bufferDeviceAddress`, `descriptorIndexing` tylko jeśli
  potrzebne). Prościej, działa na lavapipe, wystarcza na cienie/AO/odbicia.
- **Przestrzeń: widok bieżącej klatki** (camera space, bez jittera). Każde rysowanie sceny zapisuje
  swoje pozycje clip-space do bufora; compute zamienia je na przestrzeń widoku (tylko P).
  Dzięki temu nie potrzebujemy macierzy świata ani View dla geometrii.
- **Co klatkę budujemy od nowa jeden BLAS** (wiele geometrii: jedna na rysowanie,
  `PREFER_FAST_BUILD`) i TLAS z jedną instancją (macierz jednostkowa). Gra ma ~2000 rysowań
  i małą liczbę trójkątów — to jest tanie na RTX. Cache'owanie statycznych BLAS to późniejsza
  optymalizacja (etap 7), nie robić wcześniej.
- **Które rysowania trafiają do RT**: cel = back buffer, przed końcem sceny (`!g_post`),
  test głębi włączony (`rs[7]`) i zapis głębi (`rs[14]`), nie `rhw`, typ 4/5/6, bez blendingu
  albo z blendingiem i zapisem głębi. Alpha-test (`rs[15]`, liście, płoty) — w etapie 6;
  do tego czasu pomijane (flaga w logu: ile pominięto).
- **Gdzie działa RT**: nowy punkt „scena gotowa” (`scene_end()`), wspólny dla DLSS i RT.
  Kolejność: koniec sceny → build BLAS/TLAS → przebiegi RT na `color` (rozdzielczość renderowania)
  → DLSS (jeśli włączony) → post-processing i HUD gry. RT ma działać także bez DLSS.
- Wyniki RT modyfikują `color` w miejscu (compute z `storage image` na kopii albo osobny
  obraz + kompozycja) — nigdy nie piszą do back buffera w trakcie dynamic rendering
  (najpierw `end_pass()`).
- Ustawienia w menu F1 i `hta_vk.cfg`: `rt` (0 wył., 1 cienie, 2 cienie + AO), `rt_shadow`
  (siła 0..10). Gdy urządzenie nie wspiera ray query — opcja niedostępna (jak DLSS).
- RT nie zależy od NVIDIA SDK → wchodzi do publicznego wydania (GPL).

## 3. Etapy

### Etap 1 — fundamenty i weryfikacja macierzy (bez widocznej zmiany obrazu)

Cel: włączyć rozszerzenia, ustalić `scene_end()`, sprawdzić P i View.

1. `init_vulkan()`: jeśli fizyczne urządzenie ma `VK_KHR_acceleration_structure`,
   `VK_KHR_ray_query`, `VK_KHR_deferred_host_operations` (wymagane przez AS) — włącz je
   i featury (`accelerationStructure`, `rayQuery`, `bufferDeviceAddress` z Vulkan 1.2 — uwaga,
   dziś `bufferDeviceAddress` jest włączane tylko dla DLSS, nie dubluj
   `VK_EXT_buffer_device_address`). `g_rt_supported = 1`. Pobierz
   `VkPhysicalDeviceAccelerationStructurePropertiesKHR` (wyrównanie scratch).
2. Wydziel `scene_end()` z logiki w `draw()` (dziś warunek `g_mv_on`): ma działać, gdy
   aktywne jest DLSS **lub** RT; `dlss_point()` staje się jednym z kroków `scene_end()`.
   Zachowaj fallback w `end_frame()`.
3. Zmienna `HTA_VK_RT=1|2` wymusza RT w replayu (jak `HTA_VK_DLSSTEST`), `g_set.rt` w live.
4. **Weryfikacja P**: w `scene_end()` w trybie `HTA_VK_RTDEBUG=1` policz z głębi pozycję widoku
   (`z_view` z `z_ndc` dla near=1, far=∞: `z_view = 1 / (1 - z_ndc)` — wyprowadź z P i sprawdź)
   i zapisz obraz kontrolny `rtdbg_<klatka>.ppm` (np. `z_view` w skali log).
5. **Weryfikacja View/słońca**: wypisz w logu `lights9[0].dir`, `g_cam_view`, oraz kierunek słońca
   w przestrzeni widoku. Sprawdź na `game/hta_stream.bin`, czy macierz View z `SetTransform`
   zgadza się z kamerą shaderów: dla rysowań terenu (vs, `c0..c3` = VP przy W = I) porównaj
   `VP_shader` z `View * P`. Jeśli się nie zgadza, View licz jako `VP_shader * P⁻¹`
   z pierwszego rysowania terenu w klatce. Zapisz wynik w tym pliku (sekcja „Ustalenia”).

Gotowe: regresja PASS (RT wył.), lavapipe z `HTA_VK_RT=1` bez błędów walidacji,
log pokazuje kierunek słońca w przestrzeni widoku, rozbieżność VP (terrain vs View*P) < 1e-3.

### Etap 2 — przechwytywanie geometrii (najbardziej ryzykowny)

Cel: co klatkę mamy w buforach GPU wszystkie trójkąty sceny w clip space + listy indeksów.

1. **Bufor pozycji** `g_rt_pos` (DEVICE_LOCAL, `STORAGE_BUFFER | SHADER_DEVICE_ADDRESS |
   ACCELERATION_STRUCTURE_BUILD_INPUT_READ_ONLY`), `vec4` na wierzchołek, limit np. 4 M wierzchołków.
   Nowy binding w zestawie deskryptorów grafiki (np. 12, `STORAGE_BUFFER`, stage VERTEX).
2. **Push constants vertex**: rozszerz zakres 80..96 → 80..112: `vec4 hp; ivec4 rt;`
   `rt.x` = baza slotu w `g_rt_pos` (−1 = nie zapisuj), `rt.y` = początek numeracji
   wierzchołków tego rysowania (`slot = gl_VertexIndex - rt.y`). Zmień **wszystkie** shadery:
   generator (`dxso2glsl.py`, blok `VK`), `ffp.vert`; `init_pipeline_layout()`.
   Nowy sufiks cache shaderów (`_r1`).
3. W `main()` vertex shadera, **po** bieżącym `vs_body()` (nie po wywołaniu z poprzednią klatką!):
   `if (vk.rt.x >= 0) rtpos.v[vk.rt.x + gl_VertexIndex - vk.rt.y] = out_pos;` (przed `hp`).
   W `ffp.vert` analogicznie, tylko dla nie-`rhw`.
4. Na CPU w `draw()` dla rysowań kwalifikujących się do RT (sekcja 2):
   - przydziel zakres slotów: indeksowane → `rt.y = base + min_index`, liczba = `num_vertices`
     (`ST_DRAW_INDEXED` p[2], p[3] — **dziś `draw()` ich nie dostaje, trzeba dodać parametry**);
     nieindeksowane → `rt.y = start`, liczba = `prim_vertices(pt, count)`;
   - zbuduj listę trójkątów (uint32) względem slotu: dla indeksowanych czytaj `ib->cpu`
     (16/32 bit wg `ib->format`), `idx - min_index`; paski: trójkąt k = (k, k+1, k+2) z zamianą
     kolejności co drugi, pomijaj zdegenerowane; wachlarze: (0, k+1, k+2);
   - indeksy dopisz do pierścienia uploadu (wzór: `stage_alloc()`/`g_stage`), skopiuj do
     `g_rt_idx` w buforze komend klatki (przed końcem sceny);
   - zapisz opis geometrii: offset slotów, liczba wierzchołków, offset/liczba indeksów.
   Limity przekroczone → pomiń rysowanie w RT i zwiększ licznik.
5. Bariera: zapisy vertex shaderów (`VERTEX_SHADER`, `SHADER_WRITE`) → odczyt przez compute i build AS.

Gotowe: `HTA_VK_RTDEBUG=2` zapisuje liczby (rysowania w RT / pominięte / trójkąty) i obraz,
na którym compute rzutuje zapisane wierzchołki z powrotem na ekran (punkty) — pokrywają się
z geometrią na `vk_frame_*.ppm`. Walidacja 0 błędów na lavapipe, regresja PASS.

### Etap 3 — budowa BLAS/TLAS i test widoczności (kryterium poprawności całego RT)

1. Compute `rt_xform.comp`: `g_rt_pos` (clip) → `g_rt_view` (vec3/vec4 w przestrzeni widoku, P
   z etapu 1). Wierzchołki z `w <= 0` (za kamerą) — zostaw jak są (trójkąty i tak poza widokiem,
   cienie od nich nie są potrzebne), ale nie dziel przez 0.
2. BLAS: jedna geometria `TRIANGLES` na rysowanie (`vertexFormat R32G32B32_SFLOAT`, stride 16,
   `indexType UINT32`, flaga `OPAQUE` w etapach 3–5), `PREFER_FAST_BUILD`, budowa co klatkę
   do bufora z zapasem (rośnie geometrycznie, nie co klatkę). Scratch wyrównany do
   `minAccelerationStructureScratchOffsetAlignment`.
3. TLAS: 1 instancja, macierz jednostkowa, `mask 0xFF`.
4. Bariery: build → `RAY_QUERY` w compute (`ACCELERATION_STRUCTURE_READ`).
5. **Test widoczności** (`HTA_VK_RTDEBUG=3`): compute dla każdego piksela wystrzeliwuje promień
   z kamery (origin 0, kierunek przez środek piksela, z P) i porównuje odległość trafienia z głębią
   z bufora głębi. Zapisuje obraz różnic i w logu: % pikseli z różnicą > 1 % głębi.

Gotowe: na `game/hta_stream.bin` i `out/pan_stream` co najmniej 97 % pikseli geometrii
nieprzezroczystej zgodnych (różnice tylko na liściach/alpha-test, niebie, przezroczystych);
czas build + test na RTX w logu; 0 błędów walidacji; 0 Xid.

### Etap 4 — cienie od słońca

1. Compute `rt_shadow.comp` w `scene_end()` po budowie TLAS: dla każdego piksela z głębią < 1
   pozycja widoku z głębi, normalna z pochodnych głębi (krzyżowy iloczyn różnic sąsiadów,
   wybieraj mniejszą różnicę — unikaj krawędzi), promień w stronę słońca
   (`L_view` z etapu 1), `tMin` ~ 0.02 * z (bias), `tMax` duży,
   `gl_RayFlagsTerminateOnFirstHitEXT | gl_RayFlagsOpaqueEXT`.
2. Gdy `dot(N, L) <= 0` — piksel już jest w cieniu własnym: nie przyciemniaj (gra ma własne
   oświetlenie). Gdy trafienie: `color.rgb *= 1 - strength` (strength z `rt_shadow`, domyślnie 0.45).
   Gra ma wypalone oświetlenie, więc to przybliżenie — siła musi być regulowana.
3. Wyjątki: niebo (głębia 1), piksele z HUD nie istnieją jeszcze (jesteśmy przed HUD).
4. Wynik: kopia `color` → storage image (format `color` to B8G8R8A8 — sprawdź wsparcie storage;
   inaczej pośredni obraz RGBA8 i kopia/blit z powrotem).

Gotowe: obraz kontrolny z `out/pan_stream` (przed/po) — cienie od budynków/ciężarówki na
ziemi w kierunku zgodnym ze słońcem; w ruchu stabilne (bez migotania przy jitterze DLSS);
koszt na RTX ≤ 1,5 ms przy 2560×1440 (log); regresja PASS przy `rt=0`.

### Etap 5 — menu, konfiguracja, wydajność, test na żywo

1. F1: pozycje „Ray tracing” (wył./cienie/cienie+AO) i „Siła cieni”; `MENU_ITEMS`,
   `hta_vk.cfg` (`rt=`, `rt_shadow=`). Niedostępne bez wsparcia sprzętu.
2. Statystyki w linii `live: frame ...`: czas RT (zapytania timestamp albo pomiar CPU+fence).
3. Test na żywo (`tools/play_vulkan.sh` w wersji testowej jak w historii: kopia cfg, `to_gameplay.sh`
   z jazdą), linie `hitch:` nie mogą się pojawiać częściej niż bez RT.

Gotowe: działa z DLSS i bez, fps spada najwyżej ~15 %, 0 Xid, cfg użytkownika przywrócone.

### Etap 6 — liście i płoty (alpha-test) w cieniach

1. Dla rysowań z alpha-testem zapisuj także UV (drugi bufor `vec2` z `out_t0`/`in_tc`) i numer
   tekstury (indeks w tablicy deskryptorów — `descriptorIndexing`, bindless tablica
   `sampler2D` dla tekstur z tej klatki).
2. Geometria bez flagi `OPAQUE`; w `rt_shadow.comp` pętla `rayQueryProceedEXT` z obsługą
   kandydatów: interpolacja UV z barycentryków, odczyt alfy (`textureLod` poziom 0),
   `alpha >= alphaRef` → `rayQueryConfirmIntersectionEXT`. Limit iteracji pętli!

Gotowe: drzewa rzucają cienie z prześwitami; koszt nadal w limicie z etapu 5.

### Etap 7 — RTAO (okluzja otoczenia) z odszumianiem

1. 1–2 promienie na piksel, półsfera kosinusowa, długość ~2–4 m (w jednostkach gry — ustalić),
   szum niebieski/Halton z indeksem klatki.
2. Odszumianie: akumulacja czasowa z reprojekcją przez **nasze wektory ruchu** (`g_mv`,
   tylko gdy liczone — w trybie RT bez DLSS trzeba je też liczyć), odrzucanie po różnicy głębi,
   + mały bilateralny blur 5×5 po głębi/normalnej.
3. Kompozycja: `color.rgb *= mix(1, ao, ao_strength)`.

Gotowe: brak widocznego migotania w ruchu na `out/pan_stream` (metryka: średnia różnica
kolejnych klatek AO po reprojekcji), koszt ≤ 2 ms.

### Etap 8 (opcjonalnie) — optymalizacje i odbicia

- Cache BLAS statycznych obiektów: klucz rysowania jak w wektorach ruchu (`mv_draw_key`),
  geometria w przestrzeni obiektu wymaga macierzy świata — dopiero po analizie stałych shaderów.
- Odbicia na wodzie (gra ma własną refrakcję przez `StretchRect`) — osobny projekt.

## 4. Czego nie ruszać

- Wektory ruchu i DLSS (`mv_*`, `dlss_point`, `g_mv`, kopie `obj_t.hi`) — tylko integracja przez
  `scene_end()`, bez zmian zachowania.
- Uploady tekstur/buforów (`stage_alloc`, `used_seq`) — działają bez przycięć, nie cofać.
- Mysz/wejście, proxy (`proxy/`), format strumienia (`stream.h`) — RT ich nie potrzebuje.
- Kod NVIDIA (`dlss.cpp`) — RT nie może od niego zależeć.

## 5. Raportowanie

Po każdym etapie: commit (autor `Konomi12 <Konomi12@users.noreply.github.com>`, stopka
`Co-Authored-By`), krótki wpis w `docs/VULKAN_RENDERER.md`, uzupełnienie sekcji „Ustalenia”
poniżej (wartości, które okazały się inne niż w planie) i obrazy kontrolne w `out/`.

## Ustalenia

### Etap 1 (3.12.2026)

Nagrania: `game/hta_stream.bin` (klatki 16000–16002) i `out/pan_stream` (150 klatek);
replay lavapipe + walidacja, potem RTX 5080.

**Projekcja — inaczej niż w sekcji 1: far jest skończone.** `P22 = 1.00003123`,
`P32 = -1.00003123`, `P23 = 1`, `P20 = P21 = 0`, viewport głębi 0..1 → near = 1, far ≈ 32019.
Z głębi: **`z_view = P32 / (z_ndc - P22)`** (z macierzy klatki, nie na sztywno). Wzór
`1 / (1 - z_ndc)` myli się o 0,3 % przy z=100, 3 % przy z=1000 i 18 % przy z=5000.
`x = ndc_x * z / P00`, `y = ndc_y * z / P11`. Host rysuje pół piksela w prawo/dół, więc piksel
`(i, j)` odpowiada `ndc = (2i/W - 1, 1 - 2j/H)` (bez `+0.5`); z DLSS trzeba jeszcze odjąć jitter.

**View — zgodna, bez obejścia przez `VP_shader * P⁻¹`.** Rysowania w przestrzeni świata mają
`c0..c3` równe `View * P` z `SetTransform` z różnicą **0** (bit w bit; 654–662 z 876–884 rysowań
vs na jeździe, 558–559 z 913–914 na przelocie; reszta ma własną macierz świata). Jedne shadery
trzymają w `c0..c3` kolumny macierzy, inne wiersze. Kontrola z geometrią: bliskie wierzchołki
terenu rzutowane przez `View * P` trafiają w głębię co do setnych jednostki (np. 11,46/11,46;
22,65/22,66; 27,09/27,13).

**Słońce — `lights9[0].dir` „na koniec sceny” to nie jest słońce.** Gra ustawia światło 0
osobno dla wielu obiektów (kierunek w przestrzeni obiektu, czasem nieznormalizowany, a poza
back bufferem z zerowym diffuse). Host bierze kierunek, który wygrywa głosowanie wśród rysowań
w przestrzeni świata (światło włączone, kierunkowe, diffuse > 0, długość ≈ 1):
świat `(-0.5000, -0.7071, -0.5000)` (kierunek **biegu** światła) w obu nagraniach, we wszystkich
klatkach. Do słońca: `-dir`. W widoku, klatka 16001: `dir = (0.4373, -0.6649, 0.6056)`,
do słońca `(-0.4373, 0.6649, -0.6056)`, góra świata `(0, 0.9974, -0.0726)`.

**Niebo zapisuje głębię** (ważne dla etapów 2–4). Na badanych klatkach nie ma ani jednego piksela
z głębią 1,0 (jedyny `Clear` Z=1 na początku klatki): tło nieba to powierzchnia pionowa
w świecie, prostopadła do kierunku patrzenia, `z_view` ≈ 1400–1450. Założenie „niebo = głębia 1”
(etap 4) nie zadziała, a ta geometria w BLAS zasłaniałaby słońce — rozpoznana i wykluczona
w etapie 2 (niżej).

**RTX 5080:** `minAccelerationStructureScratchOffsetAlignment` = 128 (lavapipe: 8).

Jednostki świata i czasy na RTX: do ustalenia w etapach 3–4.

### Etap 2 (3.12.2026)

**„Niebo” w głębi = ściana tylko-głębia.** 6 czworokątów fixed-function (po 2 trójkąty) na klatkę,
na początku sceny (rysowania ~43–50), z `D3DRS_COLORWRITEENABLE = 0`: niewidoczne, zapisują
głębię ~1100–1500 jedn. przed kamerą. Kryterium: **maska zapisu koloru 0 → poza RT**. We
wszystkich trzech nagraniach to jedyne rysowania sceny z maską 0. Widoczna kopuła nieba ma
wyłączony test głębi, więc i tak nie przechodzi filtra. Uwaga dla etapów 3–4: głębia ściany
zostaje w buforze, więc piksele nieba trzeba rozpoznać (np. cieniować tylko tam, gdzie promień
pierwotny trafia w geometrię na tej samej odległości co głębia) — inaczej promień ze ściany
do słońca może trafić w góry i przyciemnić niebo.

**„Alpha-test = pomijamy” z sekcji 2 było za szerokie.** Gra ma alpha-test włączony na prawie
wszystkich modelach (ciężarówka, budynki, słupy, płoty; GREATER, ref 105; drogi: ref 10 +
blending). Dosłowny filtr wyrzucał ciężarówkę i drogę. Rysowanie jest teraz wycinanką (poza RT
do etapu 6) tylko, gdy **alfa wyjściowa pixel shadera zależy od tekstury** (analiza w
`dxso2glsl.py`, pole `atex` w `.meta`) **i ta tekstura ma teksele z alfą ≤ 105** (poziom 0,
> 0,1 %; rozkład jest dwumodalny: 0 % albo ≥ 0,5 %). Wyjątek: blending + ref < 64 (drogi: obcina
tylko niewidoczne brzegi) → w RT. Funkcja inna niż GREATER(EQUAL) albo ref > 105 → wycinanka.

**Liczby** (rysowania w RT / wierzchołki / trójkąty; wycinanki; ściana):

| nagranie | w RT | wierzchołki | trójkąty | wycinanki | tylko-głębia |
|---|---|---|---|---|---|
| jazda 16001 | 457 | 74 749 | 93 018 | 88 | 6 |
| przelot (150 klatek) | 582–583 | 95,8 tys. | 100,9 tys. | 51–52 | 6 |
| drive (120 klatek) | 588 | 96 772 | 101 365 | 52 | 6 |

Limity (4 M wierzchołków, 12 M indeksów, 8192 geometrii) — 0 pominięć; złe indeksy — 0.

**Kontrola reprojekcji** (`HTA_VK_RTDEBUG=2`): punkty z przechwyconych trójkątów przed buforem
głębi (czyli błędne pozycje albo krawędzie): 0,06 % (jazda), 0,01 % (przelot). Reszta leży na
powierzchni albo jest zasłonięta (daleki teren za wzgórzami). Na obrazie bez punktów zostają głównie
korony drzew (wycinanki) i niebo. Procent pikseli zgodnych zmierzy dopiero etap 3.

### Etap 3 (3.12.2026)

**Budowa co klatkę** (`rt_build()` w `scene_end()`): `rt_xform.comp` (clip → widok,
`x = (clip.x - P20 w) / P00`, `y = (clip.y - P21 w) / P11`, `z = w`; liniowe, bez dzielenia przez
`w`; wartości nieskończone/NaN → NaN w x, czyli trójkąt nieaktywny), jeden BLAS (geometria na
rysowanie, `OPAQUE`, `PREFER_FAST_BUILD`), TLAS z jedną instancją (maska `0x01`). Bufory AS i
scratch rosną geometrycznie (w całym nagraniu alokowane raz). Limity urządzenia
(`maxGeometryCount` i `maxPrimitiveCount`: 16 777 215 / 536 870 911 na RTX 5080 i lavapipe) są
sprawdzane; nadmiar jest pomijany i liczony. TLAS wolno śledzić tylko przy `g_rt_tlas_ready`.

**Rozpoznawanie pikseli ściany nieba** (do użycia też w etapie 4): wierzchołki 6 czworokątów
tylko-głębia są przechwytywane, ale nie trafiają do BLAS; shader dostaje ich 12 trójkątów i
przecina je promieniem analitycznie. Piksel należy do ściany, gdy promień po scenie nie trafia
bliżej / na głębi, a trójkąt ściany leży w odległości głębi (±1 %). Nie ma progu „1100–1500”.

**Kryterium testu** (`HTA_VK_RTDEBUG=3`, promień na piksel, `dir.z = 1`, więc `t = z_view`;
zgodność: `|t - z| <= 1 % z`): mianownik to piksele nieprzezroczystej geometrii (zgodne +
promień bliżej + promień mija/trafia dalej). Poza mianownikiem: piksele ściany (liczone
osobno) i piksele **wycinanek** — rozpoznane drugim BLAS-em budowanym tylko w tym trybie
(maska `0x02`, trafienie w pasie ±1 % wokół głębi).

| RTX 5080 | zgodne (nieprzezroczyste) | licząc wycinanki jako błąd | budowa (mediana) | test (mediana) |
|---|---|---|---|---|
| jazda 2560×1418 | 99,88 % | 86,3 % | 0,42 ms | 1,9 ms |
| przelot 1280×720 (min. ze 150 kl.) | 99,90 % | 94,3 % | 0,42 ms | 0,31 ms |

`drive_stream` (lavapipe, 120 klatek): min. 99,95 %. Budowa: 457 geometrii / 93 tys. trójkątów
(jazda), 583 / 101 tys. (przelot); xform ~0,002 ms, BLAS ~0,39 ms, TLAS 0,025 ms. Czas testu
obejmuje debugową klasyfikację (ściana, drugi promień dla wycinanek) — nie jest to koszt cieni.

Niezgodne zostają wąskie paski, w których promień trafia bliżej (0,06–0,12 % pikseli; widoczne
m.in. na poboczu drogi i pod okapem dachu; przyczyna niesprawdzona). **Wycinanki to całe drzewa razem z pniami** i
wiatrak: do etapu 6 nie rzucą cieni. „Ściana z geometrią za nią”: 0–3 piksele na klatkę.

Jednostki świata: nadal nieustalone (etap 4).

### Etap 4 (3.12.2026)

**Przebieg** (`rt_shadows()` w `scene_end()`, przed DLSS): `color` (BGRA) jest kopiowany bit w
bit do obrazu RGBA8 (storage), `rt_shadow.comp` mnoży RGB cieniowanych pikseli, kopia wraca.
Siła 0 daje klatki identyczne z RT wyłączonym. `HTA_VK_RT_SHADOW=0..10` (domyślnie 4,5 → 0,45).
Słońce: `-g_rt_sun` obrócone przez View bieżącej klatki; bez znanego słońca przebiegu nie ma.

**Piksel:** pozycja z głębi (`ndc` z piksela minus jitter DLSS: `i - jx`, `j - jy`), normalna z
różnic głębi (po stronie o mniejszej różnicy), `dot(N, L) <= 0` → bez zmian; promień od
`P + N (0,001 z + 0,03)`, `tMin = 0,002 z + 0,05`, `tMax = 5000`, pierwsze trafienie. Siła
narasta przez `smoothstep(0, 0,15, dot(N, L))`, żeby przy kącie stycznym nie było skoku.

**Przyciemniane są tylko powierzchnie obecne w TLAS** (po trafieniu cienia drugi, krótki
promień z kamery w pasie `z ± 1 %`). Obejmuje to dwie rzeczy bez progu odległości: ścianę nieba
(nie ma jej w BLAS) i wycinanki. **Liście nie przyjmują cieni:** próba z niskim słońcem pokazała,
że normalne z głębi na liściach dają czarny szum (`out/rt_etap4/test_liscie_przed_szum_po.png`).
Przy słońcu z nagrań (45°) liście nie wpadały w żaden cień. Koszt: tylko piksele w cieniu
puszczają drugi promień.

**Wyniki** (RTX 5080, replay):

| | 2560×1418 | 1280×720 |
|---|---|---|
| przebieg cieni (kopie + promienie), mediana | 0,38 ms | 0,06 ms |
| budowa BLAS/TLAS + cienie | 0,81 ms | 0,48 ms |

Piksele zmienione: 2,8 % (jazda), 1,5–1,6 % (przelot), żaden nie jaśniejszy.

**Stabilność z DLSS 2× q3** (średnia |klatka − poprzednia|, 0–255). Przelot, 148 par: cały
obraz 0,397 (RT off) → 0,404; obszar cieni (1,8 %) 1,070 → 1,374. Nieruchoma kamera (jedna
klatka powtórzona, ostatnie 16): cały obraz 0,205 → 0,209; obszar cieni 0,387 → 0,490, granica
cienia 0,62 → 1,05. Ta sama próba bez kompensacji jittera: 0,526; z odwróconym znakiem: 0,632 —
znak jest właściwy.

**Ograniczenia:**
- granica cienia drży z DLSS trochę mocniej niż te same piksele bez cienia (cień powstaje w
  rozdzielczości renderowania, jeden promień na piksel);
- powierzchnie odwrócone od słońca nie są ruszane, a normalna z głębi jest płaska na trójkąt:
  przy niskim słońcu (test 15°) teren w cieniu ma wielokątne jaśniejsze łaty
  (`out/rt_etap4/test_niskie_slonce_15st.png`). Przy słońcu z nagrań tego nie widać;
- drzewa i wiatrak nie rzucają cieni (etap 6);
- dalekie cienie nie uwzględniają mgły gry;
- jednostki świata nadal nieustalone.

### Etap 5 (3.12.2026, bez testu na żywo)

Menu F1, `rt=` / `rt_shadow=` w cfg i statystyka czasu RT w linii `live:` (opis:
`docs/VULKAN_RENDERER.md`). Domyślna siła cieni to teraz **5 → 0,5** (menu ma liczby całkowite;
w etapie 4 było 4,5). Sprawdzone w replayu: przełączenie przez te same klawisze menu w klatce N
działa od N+1, a klatki są bajt w bajt takie jak przy stałym RT wł./wył. Test na żywo (fps,
`hitch:`, pierwsze włączenie, linia `live:`) — przed nami.

### Etap 6 (4.12.2026)

**Które UV:** `dxso2glsl.py` zapisuje w `.meta` pixel shadera, którym zestawem `texcoord` czytany
jest każdy sampler, jeśli bez zmian (`atc`; ps_1_x `tex tN` → N, ps_2 `texld` z niezmienionego
`tN` → N, inaczej -1), a w `.meta` vertex shadera, które `oTN` zapisuje (`tout`). W nagraniach
wszystkie wycinanki czytają `s0` przez `t0`, bez przekształceń. Rysowanie zostaje poza RT (jak
dawniej, liczone w logu), gdy: funkcja inna niż GREATER(EQUAL), dwie tekstury z dziurami, nie
2D, UV liczone w shaderze lub niezapisywane, albo brak miejsca w tablicy. W nagraniach: **0**
takich rysowań.

**Alfa:** test na samej alfie tekstury (`a*255 > ALPHAREF`); mnożniki z shadera (stała, alfa
wierzchołka, ok. 1) są pomijane.

**Limit kandydatów 64:** po przekroczeniu liczą się tylko już zatwierdzone trafienia, czyli
piksel raczej zostaje oświetlony niż dostaje fałszywy cień. We wszystkich przebiegach
(cienie i test widoczności) limit trafiony w **0** pikselach.

**Liczby:**

| RTX 5080 | wycinanki | BLAS (oba) | cienie (mediana / maks.) | razem |
|---|---|---|---|---|
| jazda 2560×1418 | 88 rys., 14 572 tr., 17 tekstur | 0,90 ms | 0,30 / 0,38 ms | 1,23 ms |
| przelot 1280×720 | 52 rys., 20 229 tr., 12 tekstur | 0,82 ms | 0,08 / 0,25 ms | 0,94 ms |

**Test widoczności** (wycinanki liczone teraz jako geometria): jazda 97,1 % (RTX; 97,4 % lavapipe),
przelot 97,37 % (min. 97,33, lavapipe). Niezgodne to ziarno w koronach drzew: rasteryzator
próbkuje alfę z mipmapami, promień z poziomu 0. Sprawdzone: gdy rasteryzator też czyta tylko
poziom 0, jazda ma **99,48 %**.

**Kto przyjmuje cienie:** jak dotąd tylko nieprzezroczysta scena. Drzewa to całe rysowania
(liście **i pnie**) oraz wiatrak — rzucają, nie przyjmują. Płoty i słupy są nieprzezroczyste —
rzucają i przyjmują.

**Ograniczenia:**
- cienie liści są ziarniste (jeden promień, alfa z poziomu 0). Możliwa poprawa: poziom mip z
  rozmiaru piksela — nie robione;
- gra ma **własne wypalone cienie drzew** na terenie; cienie RT nakładają się na nie
  (podwójne przyciemnienie pod drzewami);
- nie sprawdzone na żywo ani pod kątem stabilności ziarna z DLSS.

### Etap 6b (4.12.2026) — miękkie cienie liści (po przeglądzie: ziarno i podwójne cienie)

- **Przepuszczalność zamiast alpha-testu:** promień do słońca najpierw sprawdza nieprzezroczystą
  scenę (trafienie = pełny cień), potem zbiera karty wycinanek: `T *= 1 - smoothstep(ref - 0,25,
  ref + 0,25, alfa)`, alfa z mipa o ok. 48 tekselach. Geometria wycinanek ma
  `NO_DUPLICATE_ANY_HIT_INVOCATION`. Warianty 24 teksele i pokrycie liniowe wyglądały prawie tak samo.
- **Siła:** cień wycinanki = siła × 0,4 (`HTA_VK_RT_FOLIAGE`) × (1 − T) ×
  `smoothstep(0,20, 0,40, jasność piksela)`. Sama słabsza siła nie wystarczała: cienie RT padają
  tam, gdzie gra ma wypalone (jasność 0,14–0,25; otwarty grunt i droga 0,43–0,60).
- **Pomiary** (przelot, klatka 17015): na jasnym gruncie 0,83 jasności (stara wersja 0,53),
  w miejscach już ciemnych 1,00 (stara 0,54).
- **Stabilność z DLSS 2× q3**, obszar cieni liści (0,3 % obrazu), średnia |klatka − poprzednia|:
  przelot — RT off 0,583, 0a2cc61 1,336, teraz 0,620; nieruchoma kamera — 0,334 / 0,989 / 0,356.
- **Koszt** (RTX 5080): cienie 0,37 ms przy 2560×1418, 0,09 ms przy 1280×720.
- **Skutki uboczne:** wiatrak, pnie i inne wycinanki też mają teraz słaby cień, a na ciemnym
  podłożu prawie żaden. Na ciemnych materiałach (np. ciemna droga) cień drzewa będzie słaby.
- **Widoczność na drodze:** w nagraniach żaden cień drzewa nie pada na drogę; pokazane tylko
  testem z wymuszonym słońcem (25°, `out/rt_etap6b/test_wymuszone_slonce_cien_na_drodze_bezRT_nowa.png`,
  0,85 jasności).

### Etap 7 (4.12.2026) — ambient occlusion (`rt=2`)

**Jednostki świata:** z bufora głębi (klatka 16002) tylna klapa ciężarówki ma 2,16, zderzak
2,42, tylne koło 1,10 — **1 jednostka ≈ 1 m**. Promień AO: **2,0** (kąty, styki, pod autem).

**Przebiegi** (po cieniach, przed DLSS): 1 promień na piksel (półsfera kosinusowa wokół normalnej
z głębi; nieprzezroczyste: najbliższe trafienie, waga `1 - (t/L)^2`; wycinanki: `1 - T` × 0,4),
zanik przy 100–150 jedn.; akumulacja 24 klatek wzdłuż wektorów ruchu (odrzucanie po głębi ±8 %);
blur 5×5 (krok 2 przy świeżej historii); przyciemnienie `siła × (1 - AO)` wygaszane w ciemnych
pikselach (jasność 0,08–0,30). Domyślna siła `rt_ao` = 6. Ściana nieba i wycinanki nie są
przyciemniane.

**Wektory ruchu:** przy `rt=2` liczone też bez DLSS (`mv_finish()` wydzielone z `dlss_point()`);
przy sile AO 0 obraz `rt=2` jest bajt w bajt równy `rt=1`.

**Migotanie** (średnia |AO(t) − AO(t−1) po reprojekcji|, skala 0–1; w nawiasie piksele
zasłonięte, AO < 0,9): przelot 0,0002 (0,0045), `drive_stream` 0,0002 (0,0047), przelot z DLSS
2× q3 0,0009 (0,0175). Kamera w nagraniach porusza się wolno (0,12–0,16 px na klatkę) — szybka
jazda nie była mierzona.

**Koszt** (RTX 5080, 300 powtórzeń klatki bez zapisu, pełne taktowanie): AO 0,47 ms
(maks. 0,8) przy 2560×1418, 0,11 ms przy 1280×720; budowa AS + cienie + AO razem 1,54 ms.
Przy bezczynnej karcie (replay z zapisem klatek, stan P8) te same przebiegi mierzyły się
nawet 10 razy wolniej (AO ok. 6 ms) — liczy się pomiar przy obciążeniu.

**Ograniczenia:** efekt jest delikatny (gra ma własną ciemność w kątach; w zakamarkach ok.
0,89 jasności przy sile 5 i 0,82 przy 8); przy poboczu drogi widać ostrą ciemną linię (to samo miejsce, gdzie
test widoczności pokazuje „promień bliżej” — prawdopodobnie brzeg drogi w BLAS, którego
rasteryzator nie rysuje; istniało już przy cieniach); nie sprawdzone na żywo.

