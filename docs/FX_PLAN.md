# Efekty wizualne — plan (mgła wolumetryczna + promienie słońca, korekcja kolorów, tekstury HD)

Plan wykonawczy w tej samej formie co `docs/RT_PLAN.md`: etapy, kryteria „gotowe”, czego nie ruszać.
Etapy robione po kolei; po każdym przegląd i test na żywo przez prowadzącego (Opus).

**Zasada nadrzędna od użytkownika: efekt ma być wyraźny, ale nie może zniszczyć klimatu gry**
(spłowiała, ciepła, postapokaliptyczna paleta, lekko zamglone dale). Dlatego:
- każdy efekt ma w menu F1 „wył.” i siłę 0..10; **domyślnie umiarkowanie** (ok. 4–5 / 10);
- przy domyślnych ustawieniach średnia jasność sceny nie zmienia się o więcej niż ~5 %, a odcień nie
  przesuwa się wyraźnie (wyjątek: świadomie wybrany styl kolorów);
- wyłączony efekt = obraz bajt w bajt jak przed zmianą (regresja + `cmp` DLSS z `out/dt5/perf_new`).

Zasady bezpieczeństwa z `docs/RT_PLAN.md` sekcja 0 obowiązują w całości, plus:
- obrazy i bufory wymieniane w trakcie klatki tylko przez `image_retire()` / listę dead,
  nigdy natychmiastowe `vkDestroy*` + `vkDeviceWaitIdle`;
- replaye nie pokrywają resetu DLSS ani zmian rozmiaru — test na żywo z `HTA_VK_VALIDATE=1` robi Opus;
- nagrania: `game/hta_stream.bin`, `out/pan_stream`, `out/drive_stream`, `out/start_stream`
  (1420 klatek od startu gry: intro + menu; replay bez zapisu klatek → katalog wyjściowy `/nonexistent/x`).

---

## FX1 — mgła wolumetryczna i promienie słońca (god rays)

Cel: snopy światła przez korony drzew i między budynkami, delikatna mgła przy ziemi i w dali,
lekka poświata wokół słońca. Korzysta z TLAS z ray tracingu (cienie promieni).

1. **Miejsce w potoku**: `scene_end()`, po cieniach/AO RT, przed DLSS; na `color`
   (rozdzielczość renderowania). Działa z DLSS i bez.
2. **Marsz promienia** w compute (`fx_fog.comp`) w **ćwiartce rozdzielczości** (pół szerokości,
   pół wysokości): od kamery do `min(głębia, zasięg mgły)`, 16–24 kroki z przesunięciem
   (blue noise / Halton z indeksem klatki). W każdym kroku:
   - gęstość: mgła wysokościowa (wykładnicza, gęstsza nisko — „góra świata” znana z etapu 1 RT)
     + stała bazowa;
   - widoczność słońca: `rayQuery` do słońca (jak cienie: nieprzezroczyste = 0, wycinanki =
     przepuszczalność z mipa jak w 6b, limit iteracji);
   - rozpraszanie: funkcja fazy Henyey-Greenstein (g ≈ 0,5–0,7: mocniej patrząc w stronę słońca).
3. **Kolor**: rozpraszanie zabarwione kolorem mgły gry (D3DRS_FOGCOLOR `rs[34]`, gdy mgła gry jest
   włączona; inaczej ciepły szary dobrany do nieba) i kolorem słońca (diffuse światła słońca).
   Zasięg/gęstość bazowa wyprowadzone z parametrów mgły gry (`rs[36]` FOGSTART, `rs[37]` FOGEND,
   `rs[38]` DENSITY jako float), jeśli są ustawione — mgła gry zostaje, nasza ją uzupełnia.
4. **Odszumianie**: akumulacja czasowa przez wektory ruchu (`g_mv`, liczone gdy efekt włączony —
   jak w RTAO) + odrzucanie po głębi; złożenie do pełnej rozdzielczości bilateralnie po głębi
   (żadnych „halo” na krawędziach budynków).
5. **Kompozycja**: `color = color * T + inscatter` (T = przepuszczalność). Niebo (ściana nieba z etapu
   RT 2/3) dostaje tylko poświatę wokół słońca, ograniczoną; nie rozjaśniać całego nieba.
6. **Bez RT** (karta bez ray query): sama mgła wysokościowa bez snopów (bez `rayQuery`).
   Gdy `rt=0`, a mgła włączona — TLAS trzeba i tak budować (koszt ~0,5–0,9 ms), opisać w menu.
7. **Menu F1 / cfg**: „Mgla i promienie: N / 10” (0 = wył.), cfg `fog=`; env `HTA_VK_FOG` dla testów.

Gotowe: obrazy przed/po w `out/fx1/` (wioska — snopy między budynkami, droga przez drzewa, dal);
koszt ≤ 1,5 ms przy 2560×1418 (RTX, zapytania timestamp); stabilność w ruchu na `out/pan_stream`
(średnia różnica kolejnych klatek nie rośnie wyraźnie względem efektu wył.); jasność średnia przy
domyślnej sile w granicy +5 %; wył. = bajt w bajt; 0 błędów walidacji; 0 Xid.

## FX2 — korekcja kolorów i tone mapping

Gra renderuje w 8 bitach (LDR) — to korekcja wyglądu, nie pełny HDR.

1. **Miejsce**: `scene_end()` na końcu łańcucha (po mgle, przed DLSS) — tylko scena 3D, **bez HUD**.
2. **Operacje** w jednym compute z tablicą LUT 3D (32³, RGBA8 albo RGBA16F), generowaną na CPU:
   łagodna krzywa „filmowa” (S-curve kontrastu w liniowym), saturacja/vibrance, temperatura i tint,
   podniesienie cieni / przytrzymanie świateł. Sterowanie: styl + siła (mieszanie z oryginałem).
3. **Style** (menu „Kolory”): `oryginal` (wył.), `naturalny` (domyślny przy włączeniu: delikatnie
   więcej kontrastu i głębi kolorów, zachowany ciepły odcień gry), `cieply` (pustynny, złoto-brązowy),
   `chlodny` (stalowy, bardziej ponury). Do tego wczytanie własnej LUT `.cube` z
   `game/mods/<mod>/lut.cube` lub `out/lut.cube` (styl `wlasny`), jeśli plik istnieje.
4. Menu F1 / cfg: `grade=` (styl), `grade_str=` (0..10).

Gotowe: obrazy wszystkich stylów na 3 scenach w `out/fx2/`; koszt ≤ 0,3 ms; `oryginal` = bajt w bajt;
przy `naturalny` jasność średnia ±5 %, brak przepaleń (piksele 255 nie przybywa > 0,5 % obrazu).

## FX3 — tekstury HD (AI upscaling ×4)

Tekstury są podmieniane **po stronie hosta** po haszu danych (jak w Remixie), więc nie trzeba znać
formatów plików gry. **Przetworzone tekstury pochodzą z plików gry — nigdy nie trafiają do git ani do
wydań** (`out/` i `ext/` są w `.gitignore`; w repo tylko narzędzia).

### FX3a — narzędzia offline (osobna sesja, równolegle; dotyka tylko `tools/`, `ext/`, `out/texrep*`)

1. `tools/texdump.py <strumień>...`: z rekordów `ST_DEF_TEX` + `ST_TEX_LEVEL` (poziom 0, face 0)
   wyciąga tekstury 2D, dekoduje formaty (DXT1/3/5, A8R8G8B8, X8R8G8B8, R5G6B5, X1R5G5B5,
   A1R5G5B5, A4R4G4B4, L8, A8L8, A8) do RGBA PNG: `out/texrep/src/<hash>.png` + `manifest.tsv`
   (hash, w, h, format D3D, ma alfę, liczba wystąpień, z którego nagrania).
   **Hash (wspólny z hostem, nie zmieniać):** FNV-1a 64-bit po kolejno: `format` (u32 LE), `w`, `h`
   (u32 LE), potem bajty poziomu 0 **ciasno upakowane** (wiersze bez paddingu `pitch`: dla DXT
   `ceil(w/4)` bloków × 8/16 B na wiersz bloków, `ceil(h/4)` wierszy; dla pozostałych `w * bpp`
   na wiersz, `h` wierszy). Zapis 16 cyfr hex małymi literami.
   Źródła: wszystkie nagrania z listy wyżej. Pomijać: render targety, tekstury < 64 px w obu
   wymiarach, kostki (cube), formaty nieznane.
2. Real-ESRGAN: oficjalne wydanie `realesrgan-ncnn-vulkan` z GitHuba autorów
   (`xinntao/Real-ESRGAN`, releases) do `ext/realesrgan/` (Vulkan, działa na RTX); model
   `realesrgan-x4plus`. `tools/texupscale.sh`: RGB ×4, kanał alfa osobno (skalowanie ×4 Lanczos,
   a dla wycinanek progowanie po skalowaniu, żeby nie rozmyć krawędzi liści), wynik
   **przeskalowany Lanczosem do min(×4, maks. 2048 px)** — mniej artefaktów „malowania”, rozsądna
   pamięć. Wynik `out/texrep/hd/<hash>.png`.
3. **Kontrola klimatu**: arkusz porównawczy 20 losowych tekstur (oryginał powiększony bilinear vs HD)
   w `out/texrep/compare.png`; tekstury z tekstem / interfejsem (HUD, czcionki, mapy) wykluczyć
   listą `out/texrep/exclude.txt` (ESRGAN psuje litery). Jeśli `x4plus` wyraźnie zmienia charakter
   tekstur (np. zbyt „plastikowo”), porównać z mieszaniem 50/50 z oryginałem powiększonym i wybrać.
4. Gotowe: liczba tekstur, czas, rozmiar na dysku, arkusz porównawczy; nic w git poza narzędziami.

### FX3b — podmiana w hoście (po FX2, w sesji głównej)

1. Przy `TEX_LEVEL` poziomu 0 host liczy hash (jak wyżej, wspólna funkcja) i zapisuje go w `obj_t`.
   Jeśli istnieje `out/texrep/hd/<hash>.png` (albo `game/mods/<mod>/textures_hd/<hash>.png`)
   i opcja włączona: wczytanie PNG (systemowy `libpng`) **w wątku tła**, potem utworzenie obrazu
   RGBA8 z pełnym łańcuchem mipów (blity) w buforze poleceń klatki i podmiana widoku tekstury.
   Do czasu wczytania używany jest oryginał — żadnych przycięć (linie `hitch:` jak bez HD).
2. Zachować z oryginału: `tex_solid` / logikę wycinanek i UV (współrzędne są znormalizowane).
3. Limit pamięci (np. 3 GB na tekstury HD), nadmiar → oryginał; licznik w logu.
4. Menu F1 / cfg: „Tekstury HD: wl./wyl.” (`hdtex=`), zmiana od następnego wczytania tekstury
   (dopuszczalne: wymaga restartu — opisać w menu).
5. `HTA_VK_TEXDUMP=1`: host zapisuje brakujące tekstury (hash nieznany) do `out/texrep/src/`
   w trakcie gry, żeby można było uzupełnić bibliotekę z dalszych poziomów.

Gotowe: obrazy przed/po z bliska (droga, ciężarówka, budynki); brak nowych linii `hitch:`;
pamięć GPU w logu; wył. = bajt w bajt; 0 błędów walidacji; 0 Xid.

## Czego nie ruszać

Proxy (`proxy/`), format strumienia, mysz/wejście, wektory ruchu i DLSS poza integracją w
`scene_end()`, uploady bez przycięć (`stage_alloc`, `used_seq`), kod NVIDIA.

## Ustalenia

(uzupełniać w trakcie: parametry mgły gry, wybrane wartości domyślne, czasy, rozmiary bibliotek tekstur)

### FX3a — biblioteka tekstur HD (offline)

- `tools/texdump.py` (5 nagrań, ok. 5 s): **253 tekstury**, `out/texrep/src` 36 MB. Manifest ma dodatkowo
  kolumny `atest` / `blend` (liczba rysowań z testem alfy / z mieszaniem, tekstura na stage 0).
- `tools/texupscale.sh` (RTX 5080): **164 tekstury HD**, całość od zera 138 s (w tym Real-ESRGAN 39 s),
  `out/texrep/hd` 491 MB PNG; rozpakowane z mipami ok. 1,8 GB w GPU (mieści się w limicie 3 GB).
  Pamięć podręczna `out/texrep/work/x4` (467 MB) może być skasowana.
- Wykluczone **89** (`out/texrep/exclude.txt`): 39 impostorów drzew, 28 HUD/interfejs, 11 map normalnych,
  4 z napisami, 3 czcionki, 2 minimapy, 2 efekty (flara, dym).
- **Wariant**: 70 % x4plus + 30 % oryginału (Lanczos), plus przywrócenie niskich częstotliwości
  oryginału (rozmycie 3 teksele). Sam x4plus wygładzał piach i żwir i ochładzał kolory (kanał R średnio
  o −3, najgorzej −7 z 255); po korekcie średni kolor różni się o ≤ 0,5. Inne warianty:
  `BLEND=1.0 tools/texupscale.sh` itd. (bez ponownego liczenia na GPU).
- Alfa: wycinanka = rysowana z testem alfy i mało wartości pośrednich (18 tekstur) — ostrzenie wokół
  progu 105; pozostała alfa (miękkie krawędzie dróg, maski połysku) tylko Lanczos.
- **Dla FX3b**: `exclude.txt` leży w `out/` (poza gitem). Impostory drzew (A8R8G8B8 256×256) gra renderuje
  przy wczytaniu i ich hash zmienia się między uruchomieniami. Nowych map normalnych / HUD ze zrzutu
  `HTA_VK_TEXDUMP=1` skrypt sam nie rozpoznaje — trzeba je dopisać do `exclude.txt`.
  Pokrycie wycinanek w mipach z blitów warto sprawdzić na liściach.

### FX1 — mgła i promienie słońca

- **Mgła gry** w nagraniach: liniowa, kolor #c2c0a5, start 256, end 1433,6; zostaje bez zmian. Słońce:
  diffuse (0,867, 0,71, 0,447), kierunek w świecie (-0,5, -0,707, -0,5). 1 jednostka ≈ 1 m.
- **Mgła (daleki składnik)**: gęstość bazowa 0,0006 + przyziemna 0,004 (skala wysokości 5, dno 6
  poniżej kamery), liczba przy sile 4; zasięg = FOGSTART gry (256; poza 32..600 przyjmowane 200).
  Światło: 0,45 × kolor mgły + 0,6 × kolor słońca z fazą HG g = 0,55, ograniczone do ok. jasności
  nieba. Jego jasność dopasowuje się do sceny (0,25..1), bo w ciemnej scenie (menu) stała jasność
  rozjaśniała obraz o 27 %. Niebo dostaje tylko poświatę wokół słońca (maks. 0,10).
- **Snopy (bliski składnik)**: zasięg **70 jednostek** (ok. 12 długości ciężarówki), gęstość 0,028 przy
  ziemi (35 % nie rzednie z wysokością, reszta ze skalą 7), faza 0,65 × HG(0,78) + 0,35 × HG(0,35),
  miękki limit 0,38, kolor ciepły (między słońcem a mgłą).
- **Odstępstwo od „tylko dodawaj światło”**: samo dodawanie podnosiło średnią jasność o 17–47 %.
  Efekt jest więc różnicą względem średniego udziału oświetlonego powietrza w klatce: więcej światła
  niż średnio rozjaśnia, mniej (cień) lekko przyciemnia.
- **Domyślna siła 4**: arkusze `out/fx1/arkusz_slonce_z_nagran.png` i
  `out/fx1/arkusz_TEST_slonce_przed_kamera.png` (wył. / 3 / 5 / 8; drugi z wymuszonym słońcem, tylko
  test). Przy 3–5 dal i dno doliny są wyraźnie zamglone, paleta zostaje; przy 8 obraz płowieje,
  zwłaszcza ciemna scena z menu. Zmiana średniej jasności przy 3/5/8: słońce z nagrań +0,1..+3,4 %,
  wymuszone +0,8..+7,8 %; przy 4 mieści się w ±5 %.
- **Kontrast snopów** (siła 4, wymuszone słońce, 95. percentyl w cieniach): menu 14, jazda 27,
  wioska 20 poziomów / 255; niebo ok. +1 poziom.
- **Kiedy widać snopy**: patrząc w stronę słońca lub w poprzek, przy drzewach i budynkach w zasięgu
  70 jednostek. We wszystkich obecnych nagraniach słońce jest za kamerą — tam snopy są prawie
  niewidoczne i zostaje głównie mgła.

- **Koszt** (RTX 5080, mediana / maks.): 2560×1418 0,58 / 0,60 ms ze słońcem z nagrania, 0,92 / 1,22 ms
  ze słońcem przed kamerą (wtedy idą promienie snopów); 1280×720 0,17–0,18 ms. Do tego budowa AS
  ok. 0,69 ms, gdy RT jest wyłączony.
- **Stabilność** na `out/pan_stream` (średnia różnica kolejnych klatek, wył. / 4 / 8): z DLSS
  0,362 / 0,353 / 0,341; bez DLSS z wymuszonym słońcem 0,130 / 0,140 / 0,144.
- **Testy**: regresja PASS (0,86–0,89 / 255); `fog=0` bajt w bajt jak przed zmianą (DLSS bez RT wobec
  `out/dt5/perf_new` 300/300; `rt=1`, `rt=2` i bez DLSS wobec 59b1818); 0 błędów walidacji na lavapipe
  (w tym `HTA_NO_RT=1`) i RTX; brak nowych Xid. Bez testu na żywo.

### FX2 — korekcja kolorów

- **Style przy pełnej sile 10** (w świetle liniowym; krzywa S przez punkt 0,22 zachowuje czerń i biel):
  `naturalny` kontrast 1,34, vibrance 0,48, saturacja 1,05, ciepło +0,012; `cieply` 1,24 / 0,20 / 1,04,
  ciepło +0,14, zieleń -0,02, lekko podniesione cienie; `chlodny` 1,34, saturacja 0,76, ciepło -0,11.
- **Arkusz** `out/fx2/arkusz_style.png` (3 sceny, siła 5, mgła 4, RT=2). `naturalny`: średnia jasność
  -2,9..+1,0 %, rozrzut jasności +1..+12 %, nasycenie +4..+12 %, pikseli 255 przybywa najwyżej
  0,008 % obrazu. `cieply` i `chlodny`: jasność -3,1..+1,1 %.
- **Domyślnie w grze: `naturalny`, siła 5.** Oddaje głębię, którą spłaszcza mgła (głębsze cienie,
  żywsze liście i drewno), a paleta i ciepły odcień zostają. Efekt jest umiarkowany; mocniej: siła
  7-10, powrót do obrazu gry: „Kolory: oryginal”.

- **Koszt** (RTX 5080): 0,067 ms (maks. 0,081) przy 2560×1418, 0,030 ms przy 1280×720.
- **Testy**: regresja PASS; DLSS bez RT wobec `out/dt5/perf_new` 300/300 plików zgodnych; `oryginal`
  (DLSS, `rt=2`, mgła 4) i obraz bez efektów bajt w bajt jak w 0e0a123; tablica `.cube` tożsamościowa
  daje obraz bajt w bajt, uszkodzona jest ignorowana, zamieniająca R i B zmienia scenę, a nie HUD;
  przełączanie stylów w menu i replaye bez błędów walidacji (lavapipe i RTX); brak nowych Xid.
  Bez testu na żywo.

### FX3b — podmiana w hoście

- **Hash** liczony przez host dla 5 nagrań: 253/253 pozycji manifestu, 164/164 plików HD użytych,
  89/89 wykluczonych pominiętych.
- **Odstępstwo od punktu 1**: mipmapy liczy wątek tła na CPU (filtr 2×2), nie blity w buforze klatki.
- **Wycinanki** dostają HD razem z alfą: sylwetki liści bez widocznej zmiany, udział liści na tle nieba
  rośnie o 1,2–1,8 punktu procentowego (nie przerzedzają się). `tex_solid` i UV z oryginału.
- **Domyślnie w grze włączone**: ciężarówka i dachy wyraźnie ostrzejsze, droga i trawa trochę, a średni
  kolor i jasność bez zmian (różnica < 0,2 / 255). Obrazy: `out/fx3/przed_po_zblizenia.png`
  (RT=2, mgła 4, `naturalny`).
- **Pamięć** (z mipami): jazda 683 MB (56 tekstur), przelot 631 MB (58), menu / start 1,4 GB (128);
  limit 3072 MB.
- **Czas** (RTX 5080): poziom gotowy po ok. 1,7 s pracy w tle (menu ok. 3,8 s), do tego czasu oryginały;
  w wątku renderującym najwyżej 4,9 ms na klatkę.
- **Stabilność** na `out/pan_stream` z DLSS (średnia różnica kolejnych klatek, wył. / wł.): 0,367 / 0,322.
- **Testy**: regresja PASS; DLSS bez RT wobec `out/dt5/perf_new` 300/300; `hdtex` wył. (DLSS, RT=2,
  mgła, kolory) bajt w bajt jak w 2d00604; zrzut `HTA_VK_TEXDUMP` 101/101 PNG identycznych z
  `texdump.py`; podmiana z `textures_hd` moda, uszkodzony PNG i limit pamięci sprawdzone; 0 błędów
  walidacji (lavapipe i RTX), brak nowych Xid. Bez testu na żywo.
- Uwaga niezwiązana: replay `out/start_stream` z `HTA_VK_DLSSTEST=2` jest bardzo wolny (41 klatek w 90 s)
  tak samo w 2d00604 — do osobnego sprawdzenia.

### FX3a (cd.) — tekstury z plików gry

- `tools/texdump.py --files` czyta `game/data/**/*.dds|tga` (3399 plików; część `.tga` to w środku DDS):
  2391 różnych tekstur ≥ 64 px (795 mniejszych i 17 kostek / wolumenów pominięte).
- **Zgodność haszy**: z 253 tekstur widzianych w nagraniach 210 ma ten sam hash z pliku (bez 39 impostorów
  drzew: 210 z 214 = 98,1 %). DDS trafiają do Direct3D bez zmian; źródła 24-bitowe stają się X8R8G8B8
  z bajtem X = 0. Pozostałe 4 to pliki TGA, które gra przy wczytaniu sama kompresuje do DXT5 (nie do
  odtworzenia; łapie je zrzut z hosta). 8 tekstur o wymiarach innych niż potęga 2 może nie trafiać.
- `manifest.tsv`: 2434 wiersze, nowa kolumna `files`. `exclude.txt`: 1201 (interfejs, czcionki, kursory,
  mapy poziomów i światła, mapy normalnych, efekty, dane shaderów, napisy i loga, gwiazdy) — reguły są
  w `texdump.py`, dopisują tylko tekstury bez gotowego HD.
- **HD razem: 1233** (164 wcześniejsze bez zmian + 1069 nowych w 304 s, w tym Real-ESRGAN 223 s),
  `out/texrep/hd` 3,3 GB. Wszystkie naraz zajęłyby w GPU ok. 13,5 GB, więc przy limicie 3 GB
  (`HTA_VK_HDTEX_MB`) licznik „over the limit” w logu trzeba obserwować.
- Tekstury spoza nagrań nie mają informacji o teście alfy: za wycinankę uznawane są tylko te z wyraźnie
  dwuwartościową alfą.

## Poprawki po teście użytkownika (zapisy „bledy rt” i „spadek klatek”)

- Obrazy: `out/bledy_rt/przed_po.png` (3 ujęcia z zapisu 00000003), `out/bledy_rt/trawa_TEST_*.png`
  (wymuszone słońce). Nagrania: `out/save_bledy_stream{,2,3}/`, `out/save_spadek_stream/`.
- Czarne plamy na drodze i płaty na górach: na tych ujęciach zniknęły; cienie ciężarówki, budynków
  i płotu zostały. Szczegóły: `docs/VULKAN_RENDERER.md`, „poprawki po teście”.
- **Trawa**: błędu „kępy nie przyjmują cienia” nie udało się odtworzyć — w nagraniach trawa przy ziemi
  jest rysowana bez zapisu głębi i ciemnieje z ziemią. Poprawka obejmuje wycinanki z zapisem głębi
  (sprawdzona na drzewach i naklejkach), do potwierdzenia przez użytkownika w miejscu błędu.
- **Spadek klatek** (slot 00000002, na żywo, 2560×1440, DLAA): bez efektów ok. 208–231 fps, ze
  wszystkimi ok. 105–120 fps; bez przycięć w trakcie gry. Koszt: ray tracing i mgła ok. 2,5 ms GPU,
  do tego DLSS i przechwytywanie geometrii na CPU; CPU hosta i GPU pracują po sobie (jedna klatka w
  locie). Po zmianach przy podobnej liczbie rysowań: 121 fps zamiast 115, RT 2,5 ms zamiast 2,9.
  Zapis powstał przed dodaniem efektów wizualnych, więc pierwotnej przyczyny pomiar nie przesądza.
  Większy zysk dałoby nakładanie CPU i GPU (dwie klatki w locie) — osobne zadanie.
- **Testy**: regresja PASS; DLSS bez RT wobec `out/dt5/perf_new` 300/300; bez RT i mgły bajt w bajt
  jak w 85c2a8b; 0 błędów walidacji (lavapipe i RTX); migotanie z DLSS bez zmian (0,374 → 0,371);
  brak nowych Xid; ustawienia i profile gry przywrócone.
- **Zmierzch** (zapis 00000004): `out/swiatlo/przed_po.png`, nagranie `out/save_swiatlo_stream/`.
  Jasność wobec obrazu gry na całym nagraniu 0,93–0,96 (przed poprawką 0,74–0,98), największy skok
  między klatkami 0,7 % (2,9 %). Dzień bez mgły bajt w bajt jak wcześniej; z mgłą różnica ≤ 0,02 / 255.

