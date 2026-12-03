# Format `.gam` (modele) i kontener `ecbnt,t`

Stan: rozpracowany na podstawie danych; 1181/1217 modeli konwertuje się poprawnie
(`tools/gam2gltf.py`). Wszystkie liczby little-endian.

## Kontener `ecbnt,t`

Używany przez `.gam` (wersja 0) i `.tile` (wersja 11).

| Offset | Typ | Opis |
|---|---|---|
| 0 | char[7] | `ecbnt,t` |
| 7 | u8 | wersja |
| 8 | u32 | liczba chunków N |
| 12 | N × {u32 typ, u32 rozmiar, u32 offset, u32 zarezerwowane(0)} | tabela chunków |

Offsety są bezwzględne. Suma = rozmiar pliku (sprawdzone na wszystkich plikach).

## Chunki `.gam`

Kolejność w plikach: `1, 2, 4, 8, F, [10], [20], [40], [80], F0, F001, F002`.

| Typ | Zawartość | Status |
|---|---|---|
| `0x1` | 16 B nagłówka (liczniki grup/stanów zniszczeń?) | nieznane |
| `0x2` | węzły | **znane** |
| `0x4` | siatki + bbox modelu | **znane** (97%) |
| `0x8` | animacje? (nazwy typu `STAND1`, dane nierównane) | do zbadania |
| `0xF` | materiały | **znane** |
| `0x10`, `0x20`, `0x40`, `0x80` | opcjonalne (kolizje/fizyka/światła?) | do zbadania |
| `0xF0` | grupy/LOD (`Main` + listy indeksów) | do zbadania |
| `0xF001` | 30 B, zaczyna się od `IVR` | do zbadania |
| `0xF002` | u32 (=1) | do zbadania |

### `0x2` — węzły (136 B każdy)

| Offset | Typ | Opis |
|---|---|---|
| 0 | char[40] | nazwa (cp1251); sufiks `_1/_2/_3` = stan zniszczenia |
| 40 | i32 | indeks rodzica, `-6666` = brak |
| 44 | f32[3] | pozycja lokalna |
| 56 | f32[4] | obrót, kwaternion (x, y, z, w); tożsamość zapisana jako (0,0,0,-1) |
| 72 | f32[16] | odwrotna macierz świata (D3D, wektory wierszowe, translacja w ostatnim wierszu) |

Węzły `LP_*` to punkty montażowe (wydech, światła, reflektor, broń).

### `0x4` — siatki

Siatki jedna po drugiej, na końcu chunka `f32 bbox_min[3], bbox_max[3]` całego modelu.

| Offset | Typ | Opis |
|---|---|---|
| 0 | char[40] | nazwa (`mesh0`, …) |
| 40 | u32 | rodzaj: 4 = statyczna, 1 = dwa zestawy wierzchołków, 2 = animacja wierzchołkowa (twarze) |
| 44 | u32 | indeks węzła |
| 48 | u32 | ? (0–5) |
| 52 | u32 | indeks materiału |
| 56 | u32 | stride wierzchołka |
| 60 | u32 | format wierzchołka (indeks w tabeli `VERTEX_*` z `hta.exe`) |
| 64 | u32 | liczba wierzchołków |
| 68 | u32 | liczba trójkątów |
| 72 | … | wierzchołki × liczba klatek, potem `u16` indeksy (3 na trójkąt) |

**Wierzchołki są w przestrzeni modelu** (nie węzła) — macierze węzłów służą tylko do animowania części.

Formaty wierzchołków:

| Kod | Nazwa | Stride | Układ |
|---|---|---|---|
| 7 | XYZNT1 | 32 | pos3, normal3, uv2 |
| 8 | XYZNCT1 | 36 | pos3, normal3, color(BGRA u8×4), uv2 |
| 9 | XYZNCT2 | 44 | + drugi uv2 |
| 10 | XYZNT2 | 40 | pos3, normal3, uv2, uv2 |
| 11 | XYZNT3 | 48 | pos3, normal3, 3× uv2 |
| 15 | XYZNT1T | 48 | pos3, normal3, uv2, tangent4 |

### `0xF` — materiały

`u32 wersja`, potem materiały do końca chunka:

| Offset | Typ | Opis |
|---|---|---|
| 0 | f32[17] | kolory (diffuse rgba, ambient, specular, emissive, moc) |
| 68 | u32 | liczba tekstur T |
| 72 | char[100] | nazwa shadera / slotu (`diffuse`) |
| 172 | T × char[48] | nazwy plików tekstur (`.dds`) |

## Otwarte kwestie

- 36 modeli (głównie `road_sign*_broken`, część masek twarzy) — rozmiar siatki
  wyznaczany heurystycznie; potrzebny kod `gamparser.cpp` z `hta.exe`.
- Znaczenie pola 48 w nagłówku siatki, chunków `0x1`, `0x8`, `0x10–0x80`, `0xF0`, `0xF001`.
