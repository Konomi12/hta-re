# Wygląd — plan L1–L4 (mniej płasko, bez utraty klimatu)

**Stan: sam plan, nic z L1–L4 nie jest zaimplementowane.** Praca wstrzymana, wznowienie za ok. tydzień.

Cel od użytkownika: gra ma wyglądać mniej płasko i surowo, ale **bez niszczenia klimatu** — efekt wyraźny,
a jednak subtelny i w oryginalnej palecie (jak przy mgle i kolorach). Dalszy kierunek: edytor wyglądu w grze
(suwaki, presety), a docelowo prawdziwy remaster.

## 0. Zasady (jak w RT_PLAN i FX_PLAN)

- Etapy po kolei: **L1 → L2 → L3 → L4**. Po każdym: commit (bez push), krótki raport z arkuszem przed/po
  w `out/look/lN/` i **stop** do przeglądu.
- Każdy efekt ma klucz w `game/hta_vk.cfg`, przełącznik w F1 i zmienną `HTA_VK_*` do testów.
- Wyłączone nowe efekty = obraz bajt w bajt jak przed etapem (DLSS, 150 klatek), `tools/vk_regress.sh`
  i `tools/vk_rt_check.sh` przechodzą.
- Bezpieczeństwo GPU: najpierw lavapipe z walidacją, potem RTX na replayu, na końcu gra na żywo; Xid przed
  i po; nigdy nie zabijać gry użytkownika; kopia i przywrócenie cfg i profili. Znana, niewyjaśniona awaria
  Xid 69 (VULKAN_RENDERER, „Awaria Xid 69”) — przy nowej zachować log z punktami kontrolnymi.
- Zmierzch i noc: każdy efekt używa wspólnego `rt_day()` (wysokość słońca), zmienia się płynnie, nigdy
  skokiem między klatkami (test: największy skok średniej jasności, wymuszona zmiana słońca).
- W repo żadnych plików gry ani kodu NVIDIA. Commit jako `Konomi12` z linią `Co-Authored-By`.
- Miejsca testowe: zapisy 00000003 („bledy rt”), 00000002 („spadek klatek”), 00000004 (zmierzch), dzień
  z `game/hta_stream.bin` i `out/pan_stream`; nagrania z zapisów: `out/save_*_stream*/`.

## 1. Budżet

Łącznie L1–L4: **≤ ok. 3 ms na klatkę** (2560×1440, DLSS, RTX 5080). Podział wyjściowy: L1 0,8 ms,
L2 0,8 ms, L3 0,2 ms, L4 1,2 ms. Punkt odniesienia dziś (zapis 2, na żywo): RT i mgła ok. 2,5 ms GPU,
105–128 fps; CPU hosta i GPU pracują po sobie, więc **koszt CPU liczy się tak samo** (zwłaszcza L4).

## 2. Jedna struktura parametrów

Wszystkie strojone wartości nowych efektów — a przy dotykaniu mgły, kolorów i RT także ich — w **jednym
miejscu**: `vk/host/look_params.h` ze strukturą `look_params` (wartości domyślne obok pól), kopiowaną co
klatkę do jednego bufora uniform (std140, ten sam plik włączany do GLSL przez `#include`). Shadery czytają
parametry z tego bloku; stałe push zostają tylko na rzeczy zależne od klatki (macierze, rozmiary).
Bez interfejsu i suwaków — to ma tylko umożliwić je później (nazwane pola, zakres w komentarzu).

```c
typedef struct {            /* std140: same grupy po vec4 */
    float day[4];           /* wygaszanie ze słońcem: próg dolny, górny (sin wysokości), klatki trzymania, klatki przejścia */
    /* L1 */ float nrm[4];   /* siła, udział otoczenia, siła w cieniu, zasięg */
    /* L2 */ float head[4];  /* jasność, kąt wewn., kąt zewn., zasięg */   float head_col[4];
    /* L3 */ float sky[4];   /* tarcza, halo, krycie chmur, prędkość */    float sky_tint[4];
    /* L4 */ float grass[4]; /* gęstość, zasięg, wysokość, wiatr */
    /* istniejące */
    float fog[4], fog_light[4], shaft[4];  /* dziś: fp[8], SHAFT_* w fx_fog.glsl, SHAFT_MAX/GAIN */
    float rt[4];             /* FAR_FADE0/1, przejście styczne, CUT_SELF */
    float grade[4];          /* tabela stylów zostaje w C; tu siła i udział po zmierzchu (0,3) */
} look_params;
```

Przeniesienie istniejących stałych ma nie zmienić obrazu (porównanie bajtowe) i być osobnym pierwszym
krokiem w L1.

## L1 — mapy normalnych i oświetlenie na piksel

- **Dane**: `tools/texnormal.py` offline z biblioteki HD (`out/texrep/hd/`, ok. 1200 plików): wysokość
  z luminancji (po usunięciu niskich częstotliwości), Sobel, siła wg klasy materiału; wynik
  `out/texrep/hd/<hash>_n.png` (BC5 albo RG8). Pomijać: niebo, HUD/czcionki/mapy (`exclude.txt`), naklejki,
  wycinanki, które po tym źle wyglądają. Lista klas i wyjątków w pliku tekstowym w `out/texrep/`.
- **Wczytywanie**: wątek `hdtex.c` (ten sam hash, przyrostek `_n`), podmiana na początku klatki jak HD;
  limit pamięci wspólny, liczony w logu (HD zajmuje dziś do 1,4 GB).
- **Shader**: ramka styczna z pochodnych ekranowych pozycji widoku i UV (bez stycznych w wierzchołkach);
  wynik jako **iloraz** oświetlenia `(a + k·max(n_szczegół·s,0)) / (a + k·max(n_geom·s,0))`, ograniczony,
  dla przegłosowanego słońca i otoczenia — kolory i oświetlenie wierzchołkowe gry zostają bazą.
  W cieniu RT i przy `day → 0` zostaje słaby relief z otoczenia.
- **Trudność**: kolor sceny powstaje w shaderach przetłumaczonych z gry (`tools/dxso2glsl.py`) i w ścieżce
  fixed-function. Wariant A: wstrzyknięcie fragmentu w tłumaczu (pozycja widoku jako dodatkowy varying,
  druga tekstura, blok parametrów) — dokładny, ale dotyka każdego pipeline'u. Wariant B: zapis normalnej
  szczegółu do drugiego załącznika i przebieg compute po scenie — mniej ingerencji, koszt pasma. Decyzja
  po prototypie na terenie i budynku.
- **Testy**: arkusz 3 miejsc × (wył./wł./2 siły); migotanie na `pan_stream` z DLSS; średnia jasność ±5 %;
  koszt GPU; czas wczytania i pamięć; brak nowych `hitch:`.

## L2 — reflektory jako prawdziwe światła

- **Źródło danych — otwarte.** W nagraniu o zmierzchu gra ustawia wyłącznie jedno światło kierunkowe
  (`SetLight` typu 3, 159 tys. rekordów, żadnego punktowego ani stożkowego): reflektory **nie są** światłami
  D3D9. Do sprawdzenia, w tej kolejności: (1) rysowania poświat/stożków (mieszanie addytywne, stała
  tekstura po haszu) → pozycja i kierunek z ich macierzy świata; (2) stałe shaderów pojazdów i terenu
  o zmierzchu; (3) stan gry przez `htamod` (RE: obiekt pojazdu, flaga świateł).
- **Efekt**: 2 światła stożkowe gracza (+ pojazdów w pobliżu, jeśli tanio): oświetlenie na piksel w przebiegu
  compute po scenie (pozycja z głębi, normalna z głębi/L1, albedo przybliżone kolorem bazowym), promień
  cienia RT do światła, udział w mgle (`fx_fog.comp`, krótki zasięg).
- Tylko gdy gra ma światła włączone; zapalanie i gaszenie przez ok. 0,25 s.
- **Testy**: zapis 4 (zmierzch) i jazda nocna; przepalenia (piksele 255), cienie bez samozacienienia,
  stabilność w ruchu, koszt z 2 i 6 światłami.

## L3 — lepsze niebo

- **Baza**: tekstura nieba gry zostaje. Niebo rozpoznajemy jak dziś po ścianie `depth-only` (`fx_sky.glsl`).
- **Dodatki** (przebieg compute na pikselach nieba, przed mgłą): barwa pory dnia z wysokości słońca, miękka
  tarcza i halo tylko gdy słońce nad horyzontem i na ekranie, warstwa chmur z szumu przesuwana w przestrzeni
  świata (kierunek promienia z macierzy widoku), barwiona kolorem mgły gry. Zakrycie tarczy przez
  geometrię przez głębię.
- Żadnych błysków: wszystkie składniki przez `rt_day()`, miękki limit jasności.
- **Testy**: obrót kamery o 360° (skoki jasności), dzień i zmierzch, szwy na horyzoncie z górami i mgłą.

## L4 — gęsta trawa i drobne detale ziemi

- **Gdzie**: trójkąty terenu z geometrii przechwyconej dla RT; klasa po haszu tekstury terenu (trawa
  i ziemia tak; droga, asfalt, skała nie) — lista w `out/texrep/terrain.txt`, narzędzie do jej ułożenia.
- **Rozsiewanie**: ziarno z pozycji w świecie (stała siatka komórek), więc nic nie wyskakuje i nie migocze;
  zanik z odległością (przerzedzanie, nie przezroczystość), kołysanie na wietrze, rysowanie instancjami
  (compute wypełnia bufor instancji, `vkCmdDrawIndirect`); wektory ruchu dla DLSS; cień słońca RT i mgła
  jak dla reszty sceny. Bez kolizji i wpływu na rozgrywkę.
- **Tekstury**: kępy i kamyki z plików gry użytkownika w czasie działania (istniejące tekstury roślin);
  nic z gry nie trafia do repo.
- **Uwaga na RT**: nowa geometria nie wchodzi do BLAS (koszt budowy); wycinanki przyjmują cień z normalną
  „góra świata” jak dziś.
- **Testy**: przejazd (popping, migotanie z DLSS), droga bez trawy, koszt CPU i GPU, pamięć.

## Pytania otwarte

1. L2: skąd brać reflektory (poświaty, stałe shaderów czy stan gry)?
2. L1: wariant A (w shaderach gry) czy B (przebieg po scenie)? Czy impostory i wycinanki dostają relief?
3. Czy tekstury terenu da się rozdzielić po haszu (teren bywa mieszany z kilku warstw w jednym rysowaniu)?
4. Czy niebo gry to jedna tekstura/kopuła, czy kilka warstw — i czy gra sama rysuje tarczę słońca?
5. Budżet CPU: czy przed L4 zrobić dwie klatki w locie (osobne, większe zadanie)?

## Ustalenia

(uzupełniane w trakcie; najnowsze etapy na dole)

### L1 — mapy normalnych i oświetlenie per piksel (zrobione)

**Podejście (odstępstwa od planu w nawiasach).**
- Wariant A': dla każdego shadera pikseli, którego tekstura ma mapę normalnych, host kompiluje *osobny wariant*
  (`tools/look_variant.py` wstawia po linii `vec4 col = …;` mnożnik `look_relief(in_tN.xy)` z `vk/host/look_relief.glsl`;
  cache `out/shadercache/<ps>_n<tc>.spv`, odświeżany gdy zmieni się `look_relief.glsl`/`look_variant.py`). Przy wyłączonym efekcie
  używane są ORYGINALNE moduły i pipeline'y (klucz pipeline'u ma pole `nv`), więc obraz jest bajt w bajt taki sam.
- Powierzchnia: bez zmian w VS. Pozycja w przestrzeni widoku jest odtwarzana w PS z `gl_FragCoord` + głębi i projekcji
  kamery (`g_cam_proj`); normalna geometryczna z `cross(dFdx(P), dFdy(P))`; ramka stycznych z pochodnych P i UV
  (cotangent frame). Krawędzie głębi (skok `dFdx(P)`) są pomijane.
- Światło: wynik to **stosunek** `(a + k·max(N_detal·L,0)) / (a + k·max(N_geom·L,0))` dla słońca (z `rt_day()`,
  słońce z poprzedniej klatki), razy stosunek światła nieba `(1 + w·N·up)` – ten drugi człon zostaje po zmierzchu i w
  cieniu, więc relief nie znika przy `day → 0`, tylko słabnie. Wynik obcięty do [0.60, 1.45], zanika z dystansem
  (pełny do 0.55·140, zero od 140) i mnoży kolor, który policzyła gra (kolory wierzchołków zostają bazą).
- (Cień RT: relief jest nakładany w PS przed cieniami RT, więc w cieniu RT zostaje relief słońca – przybliżenie.)
- Które rysowania: shader PS (nie ffp), scena na back bufferze (przed `scene_end`), z głębią i testem głębi, bez blendingu,
  lowest sampler z mapą normalnych i znanym zestawem UV (`atc`). Nieba, HUD, dekale, przezroczyste – nie.
- Mapy: `tools/texnormal.py` (numpy+PIL, bez scipy): wysokość = luminancja minus rozmycie gaussowskie (FFT, zawijane),
  Sobel, siła wg klasy (kafle terenu / tekstury modeli 1.0, obiekty 0.9, pojazdy 0.8, broń 0.6), max 512 px. Pominięte:
  `exclude.txt`, interfejs/efekty/maski/logo (po nazwach z manifestu), wycinanki (atest), blendowane, płaskie, gotowe mapy
  normalnych. Z 1233 tekstur HD: 890 map, 343 pominięte (100 wycinanek, 203 interfejs/efekty, 21 blend, 19 płaskich).
  (`out/texrep/hd/<hash>_n.png`, ~+0.36 GB na dysku.)
- `hdtex.c` czyta `<hash>_n.png` na swoim wątku i dokleja mipy mapy za łańcuchem koloru w tym samym buforze; `hd_apply`
  tworzy drugi obraz (`obj_t.nrm`). Pamięć liczona razem w limicie; `HD_FRAME_BYTES` 26 MB. Mapy są czytane tylko gdy przy
  starcie `nrm > 0` (zmiana z 0 na wł. w F1 – po restarcie; zmiana siły i wył. – od razu).
- `vk/host/look_params.h`: struktura `look_params` (kamera, słońce, siła i stałe L1; miejsce na L2–L4), kopiowana raz na
  klatkę do jednego UBO std140 (binding 15 zestawu; 14 = mapa normalnych). Stałe fog/shaft/rt/grade NIE zostały tu
  przeniesione (ryzyko dla identyczności bajtów) – zostają do osobnej, mechanicznej zmiany.
- Konfiguracja: `nrm=0..10` w `hta_vk.cfg` (domyślnie 5 na żywo, 0 w replayach), `HTA_VK_NRM`, pozycja „Relief
  (normalne)” w F1; 5 = mapy ×1.8 (`LOOK_NRM_GAIN`), 10 = ×3.6. `HTA_VK_NRM_FLIP=1` odwraca znak stycznych (test).
- Zmiany w `scene_end`/`draw`: gdy relief jest włączony, scena jest obserwowana (kamera, słońce) tak jak przy RT/mgle.

**Wyniki (RTX 5080, replaye; arkusz `out/look/l1/sheet_l1.png`, kadry `out/look/l1/crop_*.png`).**
- Efekty wyłączone: DLSS `pan_stream` 150/150 klatek identycznych z `out/dt5/perf_new`; `tools/vk_regress.sh` PASS (0.89/0.86/0.89),
  `tools/vk_rt_check.sh` PASS; lavapipe z walidacją na zapisie „porblem ze swiatlem” z reliefem: 0 błędów walidacji.
- Jasność (średnia, DLSS pan_stream, HD włączone): relief 5 vs wył. 98.72 vs 98.72 (+0.002 %, limit ±5 %).
- Migotanie (średnia |różnica| kolejnych klatek DLSS): 0.3523 vs 0.3527 – bez zmian.
- Koszt GPU sceny (znaczniki czasu, DLSS 720p→1440p, HTA_VK_LOOKTIME=1): 4.659 → 4.802 ms (+0.14 ms; budżet 0.8).
- Na żywo (2 przebiegi): 0 Xid, brak nowych `hitch:`; wczytanie map nie wydłuża ładowania poza oknem HD (wątek tła),
  pamięć HD z mapami ~1.1 GB z 3 GB limitu w przebiegu 70 s.
- Widać: grunt/droga dostają wyraźny relief (dzień), cegła i kamień na budynkach – subtelny; po zmierzchu relief jest
  słabszy (tylko światło nieba) – zgodnie z planem. Klimat i paleta bez zmian.

**Znane ograniczenia / do L2+.** Draw ffp nie dostaje reliefu. Teren w grze ma własną mapę dot3 (te tekstury pominięte).
Liczba wariantów PS jest mała (3–8 na scenę). `rt_pick_sun` jest wołane z `scene_end` również przy samym reliefie.
Dysk: do testów usunięto stare katalogi `out/dt3` (12 GB, wyniki starych przebiegów DLSS); `out/dt5` (wzorzec) zostaje.

### Poprawki L1 (uwagi z przeglądu, razem z L2)

- Relief drobnoziarnisty („skórka pomarańczy”) zastąpiony większą skalą: `tools/texnormal.py` miesza dwie skale
  wysokości (gruba 3 px + 0.25 · drobna, przy 512 px), potem normalizuje; siła zależy od materiału (po nazwie z manifestu:
  cegła/kamień/skała/drewno/metal ×1.5, piasek/ziemia/trawa/żwir ×0.55; kafle terenu 0.7, tekstury modeli 0.9, pojazdy
  0.8, broń 0.6). Mapy odtworzone (`--force`), `LOOK_NRM_GAIN` 2.4 (poziom 5 wygląda naturalnie, 10 wyraźnie).
- Skok wywołany kompilacją wariantu na pierwszym rysowaniu: warianty reliefu powstają teraz razem z shaderem bazowym
  (`def_shader` → `relief_prebuild`) i przy starcie dla całego cache (`relief_prebuild_all`, 0 ms gdy gotowe). Na żywo
  (2 przebiegi): w żadnej linii `hitch:` nie ma czasu shaderów (`shaders 0 (0 ms)`).

### L2 — reflektory (zrobione, wersja 1)

**Źródło danych (pytanie otwarte 1).** Reflektorów nie ma w danych gry: o zmierzchu jest tylko światło kierunkowe,
rysowań addytywnych poświat/stożków brak (`HTA_VK_BLENDTRACE=<kl>` wypisuje rysowania blendowane). Wybrane rozwiązanie:
**własne dwa stożki na pojeździe gracza**. Pojazd rozpoznajemy po rysowaniach z teksturą z `models/vehicles` (nazwy z
`manifest.tsv`; `hdtex.c` zna klasę każdej hashowanej tekstury, `hd_tex_class`; wymaga włączonych tekstur HD). Z stałych
VS (WVP w c0–c3, układ wierszy/kolumn wybierany przez test „macierz afiniczna”) liczymy `Mv = WVP·inv(P)` – oś i
położenie części w przestrzeni widoku. Karoserią jest największa część w promieniu 30 m. Przód pojazdu = oś lokalna +z
(`LOOK_HEAD_AXIS`, `HTA_VK_HEAD_AXIS`), rzutowana na poziom; wierzchołki stożków 3.5 m przed i 0.7 m nad początkiem
modelu, ±0.8 m na boki, lekko w dół.
- Nie ma stanu „światła włączone” z gry: reflektory świecą, gdy słońce jest nisko (`1 − smoothstep(0.15, 0.85, g_day)`),
  włączają się i gasną przez 15 klatek; brak widocznego pojazdu = brak świateł. (Odczyt przełącznika z gry – RE `htamod` –
  to osobny, ewentualny krok.)
- Pass compute `fx_headlight.comp` po cieniach/AO, przed mgłą: pozycja i normalna z głębi, albedo = kolor narysowany,
  `kolor·(1 + światło·kolor_światła)` + słaba poświata na czerni, miękki limit (bez przepaleń: odsetek pikseli ≥254 bez zmian),
  zanik ze stożka, odległości i tuż przy lampie (żeby nie świeciły na własny zderzak).
- **Bez cienia RT i bez udziału w mgle** (pominięte w v1; plan je przewidywał – do następnej iteracji).
- Parametry w `look_params` (grupa L2), cfg `head=0..10` (domyślnie 5 na żywo, 0 w replayach), `HTA_VK_HEAD`, pozycja
  „Reflektory” w F1.

**Wyniki.** Efekty wyłączone: DLSS 150/150 identyczne z `out/dt5/perf_new`, `vk_regress` PASS, `vk_rt_check` PASS. Zapis 4
(zmierzch): jasność średnia 52.7 → 54.4 (poziom 5, +3 %) → 55.9 (poziom 10); przepalenia bez zmian; różnica kolejnych klatek
0.184 → 0.236 (poziom 5; kamera się rusza, plama światła z nią). Koszt GPU samego przebiegu: 0.29 ms (poziom 5), 0.32 ms
(poziom 10) przy 2560×1418 (budżet 0.8). Za dnia efekt wygaszony (0 ms, obraz bez zmian). Na żywo 2 przebiegi: 0 Xid.
Arkusz: `out/look/l2/sheet_l2.png`.
**Ograniczenia:** orientacja osi „przód” dobrana na jednym modelu (ciężarówka): inne pojazdy mogą mieć inną oś lokalną;
karoseria może się przełączać między częściami pojazdu; przyczepy/inne pojazdy w promieniu 30 m mogą być wybrane zamiast
gracza, jeśli mają większą część.

### L2 — reflektory, wersja 2 (poprawki po przeglądzie)
- **Pojazd gracza nigdy nie jest oświetlany.** Z wierzchołków każdego rysowania z teksturą pojazdu (klasa z `hdtex.c`) liczony jest obrys lokalny + 48 próbek; części w promieniu 8 m od wybranej tworzą pudełko pojazdu (w układzie korpusu = największa część o osi „góra” zgodnej z górą widoku). Shader `fx_headlight.comp` pomija piksele w tym pudełku (+0,35 m marginesu, miękki brzeg), podobnie pasmo mgły. Pudełko liczy się z geometrii, więc zadziałało na ciężarówce i buggy.
- **Wybór pojazdu gracza:** część, której początek rzutuje się najbliżej dolnego środka ekranu (NDC 0, −0,25), a nie „największa w 30 m”.
- **Położenie lamp:** na rzeczywistym przodzie pudełka (0,3 m w głąb), 0,95 m nad najniższym punktem, ±30 % szerokości od osi. Macierz Mv = WVP·P⁻¹ ma obrót w kolumnach (nie w wierszach, jak zakładała wersja 1) — poprawione.
- **Kierunek jazdy:** oś długości pudełka; strona przodu z profilu wysokości (koniec z kabiną/wyższy = przód; waga 1) plus kamera pościgowa (waga 0,6). Pewność = proporcje długości × siła przewagi; przy niskiej pewności światła gasną (`hcos.y`), zamiast świecić w złą stronę. Sprawdzone na 5 widokach: ciężarówka przodem w lewo (zapis „światło”, „błędy”), w prawo, do kamery, od kamery oraz buggy NPC (`HTA_VK_HEAD_OTHER=1`) — kierunek poprawny w każdym. Zapis „spadek” (widok od tyłu) daje pewność 0,7.
- **Rzut światła do debugowania:** `HTA_VK_HEADLOG=1` drukuje pudełko, pewność, położenie lamp; stożek na klatce 6119 sprawdzony wizualnie (kolorowy rzut) — leży na drodze przed maską, 5–25 m.
- **Cień RT** (`fx_headlight.comp`, wariant z ray query, gdy jest TLAS): jeden promień od piksela do każdej lampy (z odsunięciem po normalnej; liście przepuszczają część światła). Bez RT działa wariant `fx_headlight_nort`.
- **Światło w mgle** (`fx_fog.comp`, przebieg 1): 12 kroków wzdłuż promienia do 45 m, wewnątrz stożków, z cieniem RT i fazą Henyeya-Greensteina; subtelne (`LAMP_DENS 0,012`), zależne od poziomu reflektorów; poza pudełkiem pojazdu. Gdy reflektory wyłączone, `lk.head.x = 0` i przebieg niczego nie dodaje.
- Koszt (RTX 5080, 2560×1418): przebieg reflektorów z RT 0,63–0,65 ms (budżet 0,8); mgła z wiązkami w granicach szumu (scena 4,44–4,55 ms z mgłą i RT). Jasność dusk: +3,8 % (5), +6,3 % (10); przepalone piksele bez zmian (0,00007); migotanie 0,064 → 0,072/0,080.

### L3 — niebo (zrobione)
- Przebieg compute `fx_sky.comp` (warianty z `fx_sky.glsl` i bez ściany nieba), po scenie, przed reflektorami i mgłą; ruszane są tylko piksele nieba (ściana depth-only / z > 1000 bez RT). Tekstura nieba gry zostaje.
- Składniki: poświata zmierzchu (proporcjonalna do 4·dzień·(1−dzień), więc zero w południe i w nocy, tylko podczas przejścia), miękka tarcza słońca z halo (tylko gdy słońce nad horyzontem i dzień ≥ ok. 0,05–0,5), chmury z szumu fbm na płaszczyźnie rzutowanej z kierunku świata (macierz widoku przez `wrot` w UBO), przesuwane w czasie świata, jaśniejsze brzegi i szarszy środek, barwione ciepło o zmierzchu. Wszystko przez wygładzony `g_day` (ten sam co w f225544), złożenie „screen”: `1-(1-col)·exp(-add)`, więc nigdy powyżej bieli i bez błysku.
- Sterowanie: cfg `sky=0..10` (domyślnie 5 na żywo, 0 w odtworzeniach), `HTA_VK_SKY`, pozycja w F1 „Niebo”. Pomoc testowa `HTA_VK_SKY_SUN=1` wstawia słońce przed kamerę (zapisy mają niski horyzont).
- Wyniki: koszt 0,10 ms (RT) / 0,055 ms (bez RT) przy budżecie 0,2; jazda 120 klatek: przesunięcie średniej jasności +0,43 stałe, zmiana między klatkami ≤0,001 (brak skoków), migotanie 0,067 → 0,069; przepalenia bez zmian. DLSS bez efektów 150/150 identyczne, vk_regress i vk_rt_check PASS, lavapipe z walidacją (RT i bez) 0 błędów, żywy bieg 0 Xid, bez shaderów w zacięciach.
- Ograniczenie: niebo w zapisach to wąski pas (kamera pozioma), więc chmury widać głównie przy patrzeniu w górę; wygląd tuningowany subtelnie, żeby grze nie szkodzić.


### L4 — trawa (zrobione)

- **Ustawienie** `grass` (0–10, domyślnie 5; F1 „Trawa”, `grass=` w cfg, env `HTA_VK_GRASS`; `HTA_VK_GRASSFAR` nadpisuje zasięg, `HTA_VK_GRASSLOG` loguje liczbę trójkątów i kart). 0 = obraz bajt w bajt jak wcześniej (DLSS 150/150 identyczne).
- **Skąd trójkąty:** z geometrii zebranej dla RT (`rt_capture_draw`). Warstwy terenu rysowane bez zapisu głębi (maskowane) dostały nowy rodzaj `RT_KIND_GRASS` — trafiają tylko do trawy, nigdy do BLAS. Klasa tekstury z `hdtex.c`: 2 = kafel `tiles/…grass…` (bez „rock”), 5 = pasy dróg `models/roads/`. Zgodnie z modelem „procedural” źdźbła nie mają tekstury; kolor bierze się z koloru podłoża (kopia sceny po cieniach RT) × gradient.
- **Rozmieszczenie:** compute `fx_grass_gen` — na każdy trójkąt (4 wątki) losowe karty (dwa skrzyżowane czworokąty, 5 źdźbeł w fragment shaderze), ziarno z kwantyzowanej pozycji świata (siatka 1/40) ⇒ nic nie skacze przy ruchu kamery. Gęstość 24 karty/jedn.² × poziom/5 (limit 192·poziom/5 na trójkąt). Zanikanie z odległością przez przerzedzanie + „wyrastanie” źdźbła z zera (bez przezroczystości), zasięg 50 (poziom 10: do 65).
- **Maski:** nachylenie (|n·up|<0,8 — brak), droga (osobny przebieg: głębia widoku pasów dróg do R32F; źdźbło odrzucane gdy w 5 próbkach ±4 px jest droga na tej głębi), wnętrze pudełka pojazdu gracza (×1,25) — brak. Budynki/obiekty: karty rysowane z testem głębi (LEQUAL), nasadzane tylko na trójkąty kafli trawy; pod obiektami zasłania je głębia.
- **Rysowanie:** jeden `vkCmdDrawIndirect` do koloru i głębi sceny, PRZED `mv_finish` (wektory ruchu kamery z głębi ⇒ DLSS dostaje poprawny ruch trawy). Kolejność w `scene_end`: shadows → trawa → mv_finish → AO → niebo → lampy → mgła. Wiatr: faza zależna od pozycji świata + czas.
- **Koszt:** powtórka RTX 1280×720, RT 2 + mgła: ok. 1,4 ms (dzień, poziom 5/10), 1,8–1,9 ms (zmierzch, gęsta trawa); na żywo średnia sceny 0,31 ms (większość czasu bez trawy). Powyżej budżetu 1,2 ms przy najgęstszych widokach — kolejna kandydatka do optymalizacji: mniejszy limit kart na trójkąt albo LOD kart. Pamięć: instancje 8 MB (262144 kart × 32 B) + maska R32F i głębia maski w rozdzielczości renderu (≈2×4 B/piksel, ~30 MB w 1440p) + 64 KB lista geometrii.
- **Ograniczenia:** wymaga GPU z RT (zbieranie geometrii); maski warstw terenu są przybliżone (cała warstwa kafla trawy, bez maski mieszania — trawa może wejść trochę na przejścia w sąsiedni kafel); karty sąsiadujące z ruchomymi obiektami nie uginają się, tylko pojazd gracza jest wycinany; fx z `HTA_VK_GRASS=0` nie dotyka ścieżek DLSS/RT.
- **Cienie płotów:** cień RT jest już w kolorze podłoża, więc źdźbła go dziedziczą; cienie płotów na trawie nie są gorsze (na poziomie 5 praktycznie bez zmian, na 10 lekko „przesypane” szumem źdźbeł).
- **Testy:** przejazd 120 klatek — migotanie klatka-klatka 0,068 → 0,068, jasność 96,53 → 96,52, max zmiana różnicy włączone−wyłączone 0,005; pan 150 klatek (zasięg 150) — brak skoków; `vk_regress`, `vk_rt_check` PASS; lavapipe + validation (RT i bez RT, poziom 10) 0 błędów; żywy przebieg 0 Xid, bez shaderów w zacięciach.

### L4 — trawa, wersja 2 (poprawki po przeglądzie)

- **Krawędzie:** nowa maska (R32G32F, jeden przebieg: R = głębia pasów dróg, G = głębia kafli trawy). Dla każdego źdźbła 3 pierścienie × 8 próbek (0,45/1,35/2,25 m, promienie krzywione szumem świata 0,65–1,35×); najbliższa droga albo brak kafla trawy ⇒ gęstość i wysokość spadają na ~2 m (`smoothstep(0,3 … 2,2·szum)`), więc brzeg jest postrzępiony, nie prosty. Na samej drodze – nic.
- **Zróżnicowanie:** płaty (szum świata, ~6 m i ~2 m) z gołą ziemią pomiędzy, wysokość kępy ±40 % (szum 1,4 m), odcień/jasność z szumu świata, kolor nadal z podłoża; podstawa źdźbła ciemniejsza (0,38 → 1,18).
- **Daleki zasięg:** LOD – karty rosną ×2,2 i rzedną 1/lod² od 15 % do 80 % zasięgu, a od 55 % do 100 % przerzedzanie + wyrastanie; kolor z podłoża, więc przejście do tekstury bez linii.
- **Koszt:** odczyt koloru sceny w miejscu (bez kopii obrazu, −0,65 ms), tani test przerzedzania przed szumami. Zmierzone w powtórce RTX (RT 2 + mgła): dusk 0,87 ms (poziom 5) / 1,14 (10); dzień 1,08 / 1,29. Wcześniej 1,37–1,43 / 1,84–1,93. Poziom 10 na dniu przekracza 1,2 ms (udokumentowane). Profil: maski ≈0,4 ms, generator ≈0,3, rysowanie ≈0,1 (dusk, `HTA_VK_GRASSSTAGE=1..3` zatrzymuje po etapie).
- **Testy:** DLSS 150/150 identyczne z wyłączoną trawą; regress, rt_check PASS; lavapipe RT i bez RT, poziom 10: 0 błędów; żywy przebieg 0 Xid, bez shaderów w zacięciach. Migotanie (pan 150 klatek, zasięg 90): 0,111 → 0,124 klatka-klatka. Przejazd 120 klatek: bez trawy w kadrze (różnica 0).
- **Uwaga:** kafle „grass_*” w tych zapisach często leżą pod innymi warstwami, więc na zielonych łąkach trawy jest mało — gęstość zależy od tego, które warstwy gra rysuje jako klasę 2.

## Pauza 2026-12-18 — stan po teście na żywo v0.6.0

- **Wydane:** v0.6.0 (L1–L4), potem v0.6.1: reflektory i trawa domyślnie wyłączone (`HEAD_DEFAULT`/`GRASS_DEFAULT` 0, commit fdc659f). Relief i niebo zostają na 5.
- **Zgłoszenie użytkownika z gry na żywo:** trawa wygląda źle i widać ją tylko na ~3 m; reflektory często się nie zapalają; kierunek świecenia idzie za kamerą, a nie za autem.
- **Przyczyna kierunku:** w wyborze przodu auta była waga 0,6 dla kierunku kamery. Testy na zapisach tego nie wychwyciły, bo kamera stała za autem.
- **Rozpoczęte (gałąź `wip/l2-live-heading`, 2d31bc0, NIETESTOWANE na żywo):** bez udziału kamery; przód auta = profil wysokości (0,7) + kierunek ruchu auta między klatkami (do ±2, pamiętany na postoju). Diagnostyka: `HTA_VK_VEHPROBE`, `HTA_VK_HEAD_FORCE` (lampy w dzień), `HTA_VK_HEADLOG` (macc, day, valid, linia world).
- **Do zrobienia po wznowieniu:**
  1. L2: test na żywo, kamera krążąca wokół stojącej ciężarówki (plamy muszą zostać przy aucie), jazda i skręty; ustalić, czemu lampy się nie zapalają (confidence, `g_look_head_on`, wybór pojazdu).
  2. L4: znaleźć różnicę na żywo (zasięg ~3 m przy DLSS/upscaler=2 i niższej rozdzielczości renderu, jednostki głębi, rozdzielczość masek, limit kart na trójkąt); przebudować wygląd (cieńsze, liczniejsze źdźbła, wiatr, kolor z podłoża, miękkie brzegi). Jeśli w budżecie nie da się zrobić ładnej trawy, powiedzieć to wprost.
  3. Odtąd głównym dowodem są testy na żywo, nie tylko odtworzenia. Przed każdym testem `pgrep -x hta.exe`.
- **Znane:** trawa rzadka na zielonych łąkach; cienie płotów zaszumione na poziomie 10.

## Wznowienie 2026-12-21 — v0.7.0: reflektory i trawa naprawione, sprawdzone na żywo

- **L2, kierunek i gaśnięcie.** Osie pojazdu były czytane z kolumn macierzy zamiast z wierszy, więc przód był odbity lustrzanie względem kamery (stąd „kierunek zależy od kamery”). Po poprawce przód to zawsze lokalna oś +Z modelu: bez profilu wysokości, bez zgadywania z ruchu i bez „confidence”. Pojazd gracza = pionowa część, której początek leży na środkowej linii widoku; pudło budują tylko części o tej samej orientacji (wcześniej podjeżdżający wróg przejmował lampy). Na żywo: zgodność ruchu z przodem 1,00, lampy włączone w każdej klatce, światło zostaje przy aucie podczas obrotu kamery. Doszła poświata samych lamp.
- **L4, zasięg ~3 m.** Generator odrzucał każdy trójkąt terenu z wierzchołkiem za kamerą (czyli cały teren przy graczu) i miał limit 192 kęp na duży trójkąt; zostawało 0–160 kęp. Nowa wersja: mapa terenu z góry (1024², 0,16 m/teksel: wysokość, drogi, skała) i siatka świata co 0,5 m, każde źdźbło to osobna geometria. Miejsce trawy bierze się z mapy kolorów poziomu (tekstura 2 terenu): zieleń/czerwień powyżej średniej mapy, która zmienia się z porą dnia. Zasięg 75 m. Koszt na żywo: średnio ok. 0,15 ms/klatkę (średnio 40 tys. źdźbeł, maks. 112 tys.).
- **Narzędzia.** `tools/live_test.sh <zapis> <sekundy> <katalog>`: bezobsługowy test na żywo (ustawienia użytkownika wracają na miejsce). Odczyt obrazu z GPU używa pamięci buforowanej: odtworzenie 137 s -> 6 s. `HTA_VK_OUTFROM`, `HTA_VK_SNAPDIR`, `HTA_VK_TILELOG`.
- **Znane:** raz na kilkanaście odtworzeń sterownik NVIDIA (620.85.02, libnvidia-gpucomp) przerwał proces przy zamykaniu (SIGILL), po zapisaniu wyniku; 6 powtórek bez błędu. Sprawdzony tylko region 1; w pozostałych próg zieleni jest nieprzetestowany.

## Po teście użytkownika 2026-12-22 — v0.7.1

- Reflektory: zamiast jednego promienia cienia szukana jest wysokość nad ziemią (0–1,7 m), z której widać lampę. Drobne załamania terenu
  tylko lekko przyciemniają, ściany i auta zasłaniają. Obiekty bliżej niż 2,5 m od lampy nie rzucają cienia.
- Niebo: hash szumu chmur na liczbach całkowitych (ułamkowy dawał na NVIDIA szwy między komórkami; na lavapipe niewidoczne).
- Trawa: płytki `ground_fall*` i `region2/grass_3` to pola uprawne (klasa 8, gcls 16) — bez trawy. Potwierdzone pozycjami upraw z `grass.xml`
  (chunk 3: komórka, liczba typów, 0; potem typ, liczba, n × 6 float: x, y, z, skala, cos, sin; siatka płytek przesunięta o pół kratki).
- Trawa pod autem rośnie, ale niska; źdźbła z zasłoniętym korzeniem biorą kolor najbliższej widocznej ziemi (była ciemna obwódka).
- `vk/host/texclass.tsv` (hash → nazwa) jest w repo i w paczce: bez niego v0.7.0 nie rozpoznawała aut ani terenu bez własnego zrzutu tekstur.
- Zamknięcie okna kończy też `hta.exe`.

### Druga tura uwag — v0.7.2

- Pola: siatka `level.tile` (płytka jest wyśrodkowana na węźle siatki, nie wypełnia kratki) + pozycje upraw z `grass.xml`, bit na 2 m, w pamięci karty.
  Poziom rozpoznawany po mapie kolorów (`maps/…` w `texclass.tsv`, klasa 9). Poprzednia klasyfikacja po nieprzezroczystej warstwie była przesunięta.
- Trawa w dwóch rundach: źdźbła do 75 m (mapa 0,16 m/teksel), kępy 45–240 m (0,63 m/teksel, kratka 2 m). Razem ok. 0,7 ms na RTX 5080.
- Reflektory: lampa o promieniu 0,42 m, 10 promieni na lampę z różnych wysokości; ziarno zmienia się co klatkę tylko przy DLSS.
- Wyjście z programu przez `_exit`: wątek sterownika NVIDIA działał jeszcze po wyładowaniu biblioteki (sporadyczny SIGSEGV/SIGILL po zakończeniu pracy).

### Trzecia tura uwag — v0.7.3

- Gęstość trawy: płynna mapa 16 bitów na 2 m (`field_load`): rodzaj ziemi (`tile_grass`), dzikie rośliny z `grass.xml`, bit pola. Kolor terenu (średnia z 5 próbek)
  tylko przerzedza. Koniec z twardym progiem na mapie 4 m/teksel.
- Dzicz: kępy (`tussock`), miejsca zarośnięte / wydeptane / wyschnięte / zachwaszczone; pięć rodzajów źdźbeł (część całkowita `a.w`):
  trawa, sucha, badyl z kłosem, chwast, położona. Brzeg drogi poszarpany szumem (od 3 m cofnięcia do 1,9 m wejścia na jezdnię).
- Źdźbła tuż przed kamerą maleją do zera (1,5–5 m).
- Światła innych aut (`veh_others`): części na wspólnej ramie śledzone w świecie, jeden stożek na auto, 5 promieni cienia, do 6 aut, do 140 m.
  Świecą tylko auta, które jechały w ostatnich 1800 klatkach (wraki zostają ciemne). Auta poza kadrem gra nie rysuje, więc nie świecą.
  Bez smug w mgle. Test: `HTA_VK_OTHERS_FORCE=1`, `HTA_VK_HEADLOG=1` (wiersze `others:`).
- Do zrobienia: śmieci, złom i gruz na ziemi (osobne modele).

## Czwarta tura — v0.7.4 (rośliny w oddali, powietrze, kępki)

Tylko rzeczy wizualne; wraków i złomu nie dodajemy, bo logika gry by ich nie widziała.

- **Krzaki i drzewa** (`fx_flora.h`, `flora*.vert/frag`; `flora=0..10`, `HTA_VK_FLORA`): modele `.gam` regionu z kopii gracza, miejsca liczone raz
  na poziom z `displace.bin`, `water.raw`, `levelroads.xml`, `world.xml`, `static_obstacles.xml` i mapy pokrycia trawy. Bez kolizji, więc drzewa
  stoją co najmniej 32 m od osi drogi. Kolor i mgła są brane z rysowań drzew przez samą grę (`flora_observe`).
  Testy: `HTA_VK_FLORALOG`, `HTA_VK_FLORADUMP=plik`, `HTA_VK_FLORATIME`, `HTA_VK_LEVEL=r2m1` (dane innego poziomu).
- **Powietrze** (`fx_air.h`, `air.vert/frag`; `air=0..10`, `HTA_VK_AIR`): kurz, liście, pyłki, ptaki. Bezstanowe; bez wektorów ruchu.
- **Trawa** rośnie kępkami po 8 źdźbeł z jednego miejsca.
- Niezrobione: mgiełka w dolinach, słup dymu na horyzoncie.
