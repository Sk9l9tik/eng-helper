# EngHelper

Screen overlay for reading English on Wayland. Started by a hotkey, it takes a
screenshot, recognizes the text around the cursor and lets you click a word to
see its definition, translation in context, pronunciation, CEFR level and
Wiktionary info, and add a mining card to Anki.

## How it works

- Screenshot by `grim`, cursor position from `hyprctl` (Hyprland).
- OCR with Tesseract (`tessdata_fast` English model) and OpenCV, only in a
  square around the cursor, extended to whole text lines.
- Overlay window with Qt6 + LayerShellQt.
- Definitions and sentence rebuild through OpenRouter (free models), or a local
  model in ollama with `--local`.
- Offline dictionaries: FreeDict eng-rus, Wiktionary, Simple English
  Wiktionary, CEFR-J / Octanove, FrequencyWords.
- Cards are added through AnkiConnect (Lapis note type, deck `Mining`); while
  Anki is not running, straight to its collection by `tools/anki_add.py`, so
  Anki need not be kept running. The cards show up when Anki starts.

## Requirements

Arch Linux package names, a wlroots compositor (Hyprland is needed for the
cursor position). Full list with comments in [`requirements.txt`](requirements.txt).

```sh
sudo pacman -S --needed gcc cmake pkgconf \
    opencv vtk hdf5 tesseract leptonica qt6-base qt6-multimedia qt6-svg \
    layer-shell-qt zlib curl grim python
```

Optional:

- `ollama` — for `--local`: `ollama pull translategemma:4b`
- Anki with the AnkiConnect add-on (code `2055492159`) and the
  [Lapis](https://github.com/donkuri/lapis) note type

## Build

```sh
cmake -B build
cmake --build build -j
```

CMake downloads `eng.traineddata` (tessdata_fast) into `build/tessdata` at
configure time.

Optional offline regressions (no translation services or display needed):

```sh
cmake -B build -DENGHELPER_BUILD_TESTS=ON
cmake --build build -j
ctest --test-dir build --output-on-failure
```

## Data

```sh
python3 tools/fetch_dictionaries.py               # -> ~/.local/share/EngHelper
python3 tools/fetch_dictionaries.py --all-audio   # optional: all pronunciations now, several GB
```

## OpenRouter key

Taken from `OPENROUTER_API_KEY`, otherwise from
`~/.config/EngHelper/openrouter.key` (a compositor hotkey starts the app
without the shell's variables). Without a key the local model is used.

## Run

```sh
./build/EngHelper                    # once: overlay for the current screen, quits on Esc
./build/EngHelper --daemon           # background: hold Shift alone ~0.3 s to show the overlay
./build/EngHelper --local            # definitions from the local ollama model, not OpenRouter
./build/EngHelper --help
```

`--daemon` keeps the OCR models loaded, so the overlay shows up faster. It
reads the keyboards from `/dev/input` (Wayland gives no keys to a window
without focus), so the user must be in the `input` group:

```sh
sudo usermod -aG input $USER   # then log in again
```

Autostart in Hyprland: `exec-once = /path/to/eng-helper/build/EngHelper --daemon`

Controls:

- click a word — its card; ordinary neighboring words are not included.
  A word inside a dictionary expression selects the longest matching expression,
  including “more than meets the eye” and inflected forms such as “spilled the
  beans”. The full expression and its translation are saved to Anki
- the sentence translation is reused when selecting other words in the same
  context; only the matching Russian word or expression is highlighted.
  The ↻ button explicitly requests and retains another translation
- hold Shift and hover a word — its card, without a click
- in `--daemon`, like Yomitan: hold Shift over a word — its card; keep holding
  it and hover other words. Words are not outlined, only the one under the
  cursor is highlighted. Shift released with no card, a click on empty space
  or Esc closes the overlay
- R — another sentence around the selected word
- click on empty space — hide the card, Esc — close the overlay

Hyprland hotkey example:

```
bind = SUPER, E, exec, /path/to/eng-helper/build/EngHelper
```

## Project layout

```
src/                  C++ sources (main.cc, UI, OCR parser, dictionaries, LLM clients, Anki, audio)
tools/                fetch_dictionaries.py — downloads the dictionary data
                      anki_add.py — adds a card while Anki is not running
CMakeLists.txt
requirements.txt      system packages
```

## License

[MIT](LICENSE)
