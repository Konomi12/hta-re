# Modowanie Hard Truck Apocalypse (hta-re)

## Loader modów (`htamod.dll`)

Gra trzyma prawie wszystko jako luźne pliki w `data/` (XML, Lua, DDS, `.gam`, OGG), więc niemal
każdy element da się zmienić. Loader pozwala robić to **bez ruszania oryginalnych plików**:

```
game/
  hta.exe            ← kopia z dodanym importem htamod.dll (tools/add_import.py)
  hta_orig.exe       ← oryginał
  htamod.dll
  mods/
    modlist.txt      ← opcjonalnie: kolejność modów (pierwszy wygrywa), '#' lub '-' wyłącza
    htamod.log       ← co zostało podmienione
    moj_mod/
      data/maps/r1m1/triggers.xml   ← zastępuje data/maps/r1m1/triggers.xml
      data/scripts/autoexec.lua
      data/models/...               ← nowe pliki też są widoczne dla gry
```

- Bez `modlist.txt` aktywne są wszystkie katalogi w `mods/`, alfabetycznie.
- Podmieniane są tylko **odczyty** z `data\…` (zapisy profili i logi idą tam, gdzie zawsze).
- Listowanie katalogów pod `data\` jest scalane, więc pliki istniejące wyłącznie w modzie
  trafiają do indeksu zasobów gry.
- `HTAMOD_TRACE=1` wpisuje do `htamod.log` każdy plik, który gra czyta (dobre do szukania,
  co edytować).

Instalacja w kopii roboczej:

```bash
cd proxy && i686-w64-mingw32-gcc -O2 -shared -static-libgcc -o htamod.dll htamod.c && cp htamod.dll ../game/
cd ../game && cp hta.exe hta_orig.exe && python3 ../tools/add_import.py hta_orig.exe hta.exe htamod.dll htamod_init
```

Sprawdzone w grze: podmiana `data/scripts/autoexec.lua` (Lua ma dostęp do biblioteki `io`),
tekstur terenu `data/tiles/...` i tekstu dialogu misji `data/maps/r1m1/strings.xml`
(`docs/img/mod_dialog_override.png`).

## Gdzie co jest

| Co | Pliki |
|---|---|
| Lista poziomów, parametry mapy | `data/maps/<poziom>.ssl` (XML: pogoda, pora dnia, mapy wysokości) |
| **Skrypty misji** | `data/maps/<poziom>/triggers.xml` — wyzwalacze `<trigger>` ze zdarzeniami (`GE_TIME_PERIOD`, `GE_END_CINEMATIC`…) i kodem Lua w `<script>` |
| Obiekty na mapie (pojazdy, NPC, miasta) | `data/maps/<poziom>/dynamicscene.xml`, `world.xml` |
| Teksty, dialogi | `data/maps/<poziom>/strings.xml`, `dialogs.xml` |
| Przerywniki | `cinematriggers.xml`, `camera_paths.xml` |
| Drogi, ścieżki AI | `roads.xml`, `levelroads.xml`, `external_paths.xml` |
| Zadania (questy) | `data/gamedata/quests.xml` (opis składni po rosyjsku: `quest_readme.txt`) + `data/scripts/queststates.lua` |
| Definicje obiektów, pojazdów, broni | `data/gamedata/gameobjdefs.xml`, `gameobjects/`, `vehicleparttypes.xml`, `affixes.xml` |
| Relacje frakcji | `data/gamedata/relationship.xml` |
| AI | `data/gamedata/lua/*.lua` |
| Funkcje globalne Lua dostępne w skryptach | `data/scripts/globalfunctions.lua`, `core.lua`, `cheats.lua` |
| Modele 3D | `data/models/**.gam` — podgląd/eksport: `tools/gam2gltf.py` |
| Shadery | `data/shaders/*.fx|vs|ps` (HLSL / asm, kompilowane przy starcie) |
| Efekty postprocessu | `data/posteffects.xml`, `data/fx/` |

Pliki XML są w kodowaniu **windows-1251** — edytor musi je tak zapisywać.

## Raytracing — stan rozpoznania

- Renderer to D3D9 z efektami `.fx` (SM 1.1/2.0). Projekcja trafia do urządzenia przez
  `SetTransform(D3DTS_PROJECTION)` (`IRenderer::m198`), macierze świata/widoku idą w stałych
  shaderów.
- Najkrótsza droga do RT: **NVIDIA RTX Remix** (open source, działa jako zamiennik `d3d9.dll`,
  również pod Protonem) w trybie *vertex capture*, z uzupełnianiem `SetTransform` przez nasze
  proxy renderera tam, gdzie Remix tego potrzebuje.
- Droga docelowa: własny renderer (zamiast `dxrender9.dll`) na Vulkanie z RT — interfejs
  `IRenderer` (347 metod) jest już zmapowany i logowany przez proxy.
