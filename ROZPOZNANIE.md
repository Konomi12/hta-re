# Hard Truck Apocalypse / Ex Machina — rozpoznanie (2026-12-03)

Wersja: Steam, buildid 1635413, `hta.exe` "ExMachina release build v1.03 (Jan 19 2006)".
Instalacja: `~/.local/share/Steam/steamapps/common/Hard Truck Apocalypse`

## Pliki wykonywalne

| Plik | .text | Rola | Interfejs |
|---|---|---|---|
| `hta.exe` | 5,8 MB | cała gra + silnik m3d | eksportuje 11 symboli (AI bossów, natywne funkcje skryptów) |
| `dxrender9.dll` | 1,4 MB | renderer Direct3D 9 (+ statycznie D3DX) | **jeden eksport: `createIRenderer`** |
| `input_di8.dll` | 25 KB | wejście DirectInput 8 | **jeden eksport: `createIInput`** |
| `sound.dll` | 51 KB | dźwięk przez FMOD 3.x | **jeden eksport: `createISound`** |

- Kompilator: **MSVC 7.1 (Visual Studio .NET 2003)**, linker 7.10, CRT `msvcr71/msvcp71`, MFC 7.1.
- Ścieżki PDB zostały w plikach (`...\truxx\bin\Release\game.pdb`), same PDB nie są dołączone.
- **RTTI wyłączone** w kodzie gry (tylko klasy `std`), więc nazwy klas trzeba odtwarzać z innych źródeł.
- Brak zabezpieczeń / packerów (tylko `fmod.dll` jest spakowany UPX — to biblioteka zewnętrzna).

## Ślady ułatwiające dekompilację

- **372 nazwy plików źródłowych** w `hta.exe` (asercje i logi z `__FILE__`/`__LINE__`), np. `truxx\server\objects\guns\*`, `truxx\game\uiwindows\*`, `truxx\engine\scene\*`. Daje to mapę modułów i często przypisanie funkcji do pliku.
- Log gry (`exmachina.log`) wypisuje `plik.cpp[linia]` przy każdym komunikacie.
- Eksportowane symbole z pełnymi przestrzeniami nazw: `ai::Boss04`, `m3d::cmn::XmlFile`, `CMiracle3d`, `m3d::sArgStack`.

## Biblioteki zewnętrzne (nie trzeba dekompilować — podpinamy źródła)

| Biblioteka | Wersja | Do czego |
|---|---|---|
| ODE (Open Dynamics Engine) | ~0.5 (2004-05) | fizyka pojazdów |
| OPCODE | 1.3 | kolizje |
| Lua | **5.0** | skrypty gry/AI/questów |
| TinyXML | ~2.3 | XML |
| zlib | 1.1.4 | kompresja |
| D3DX9 (w dxrender9) | DX9 SDK 2005 | kompilacja shaderów, matematyka |
| FMOD | 3.x | dźwięk |

## Dane (`data/`, 872 MB, 6909 plików, luzem — bez archiwów)

- Standardowe: DDS (2969), OGG (617), WAV (440), TGA (427), XML (496), shadery HLSL/asm (`.fx`, `.vs`, `.ps`, `.asm`).
- **Logika w Lua jako tekst źródłowy** (`data/scripts/*.lua`: AI, questy, dialogi, sterowanie).
- XML (windows-1251): `.psys` (cząsteczki), `.ssl` (konfiguracja map), `weather.xml`, `posteffects.xml`.
- Własne binarne:
  - `.gam` (1217 plików, modele/sceny) i `.tile` — wspólny kontener z sygnaturą `ecbnt,t`, układ chunków (typ, offset, rozmiar). Do rozpracowania.
  - `.cpt` (`CPT9FILE`), `.raw` (prawdopodobnie mapy wysokości), `.cliff` (tekst, wersja).

## Wnioski

1. **Renderer, wejście i dźwięk da się wymienić bez dotykania `hta.exe`** — wystarczy napisać własne
   `dxrender9.dll` / `input_di8.dll` / `sound.dll` implementujące te same interfejsy
   (vtable zwracana z `createI*`). To najszybsza droga do unowocześnienia grafiki
   (szeroki ekran, wysoka rozdzielczość, nowe shadery, Vulkan/GL przez SDL) i pierwszy kamień milowy.
2. Spora część `hta.exe` to znane biblioteki (ODE, OPCODE, Lua 5.0, TinyXML, zlib, STL) —
   identyfikacja sygnaturami usuwa je z zakresu dekompilacji.
3. Logika rozgrywki jest w dużej mierze w Lua/XML, czyli już czytelna.
4. Reszta `hta.exe` (silnik m3d, serwer obiektów, UI) — stopniowa dekompilacja przez DLL podmieniający funkcje.

## Proponowane kamienie milowe

1. **Narzędzia** — baza Ghidry z sygnaturami bibliotek; konwerter `.gam` → glTF; uruchamianie gry przez Proton/Wine z logowaniem.
2. **Nowy renderer** — odtworzenie interfejsu `IRenderer` z wywołań w `hta.exe`, proxy-DLL logujący wywołania, potem własna implementacja.
3. **Wejście i dźwięk** — to samo dla `IInput` (SDL2, pady) i `ISound` (np. OpenAL/miniaudio zamiast FMOD 3).
4. **Dekompilacja `hta.exe`** moduł po module (`truxx\engine`, `truxx\server`, `truxx\game`) przez wstrzykiwany DLL.
5. **Port natywny** — własny plik wykonywalny, Linux x64, później ARM.
