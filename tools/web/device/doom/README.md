# doom (studio console)

Type `doom` (drawn as text) or `doompx` (drawn as pixels) in the device page's console. It starts in
the first level (medium skill). W/S or up/down walk, A/D or left/right turn, Q/E strafe, ctrl fires,
space opens doors, shift runs, esc is the game's menu (hold esc to leave fullscreen), ctrl+c leaves. The game runs in the studio, not on the SP-1.

This folder is an exception to the repository's license:

| File | What | License |
|---|---|---|
| `doom.mjs`, `doom.wasm` | [doomgeneric](https://github.com/ozkl/doomgeneric) at `e257a09527062bfb986b6e5e0780839b6cbd5b71`, built with emscripten | GPL-2.0 (`LICENSE`) |
| `doomgeneric_sprl.c` | this port's platform layer (frames to the page, keys from it, sound effects and music to it) | GPL-2.0 |
| `freedoom1.wad` | game data from [Freedoom](https://freedoom.github.io) 0.13.0, not in git: download it and put it here | BSD-3-Clause (`FREEDOOM-COPYING.txt`) |

The drawing, the key mapping (`../doomterm.mjs`) and the sound (`../doomaudio.mjs`: effects from
the WAD's own samples, music on a small square/saw synth) are under the repository's license.

Rebuild: copy `doomgeneric_sprl.c` into doomgeneric's `doomgeneric/` folder, add an empty
`stub/SDL_mixer.h` there (`i_sound.c` includes it with sound on; nothing uses SDL), then from there:

```sh
SRC=$(sed -n 's/^SRC_DOOM = //p' Makefile.emscripten | tr ' ' '\n' \
  | grep -vE "doomgeneric_emscripten|i_sdlmusic|i_sdlsound" | sed 's/\.o$/.c/')
docker run --rm -u $(id -u):$(id -g) -v $PWD:/src -w /src emscripten/emsdk:latest emcc -O2 \
  -DDOOMGENERIC_RESX=320 -DDOOMGENERIC_RESY=200 -DFEATURE_SOUND -Istub -w $SRC doomgeneric_sprl.c \
  -sMODULARIZE -sEXPORT_ES6 -sEXPORT_NAME=createDoom -sENVIRONMENT=web -sALLOW_MEMORY_GROWTH \
  -sINVOKE_RUN=0 -sEXIT_RUNTIME=0 -sFORCE_FILESYSTEM -sEXPORTED_RUNTIME_METHODS=FS,callMain,HEAPU32,HEAPU8 \
  -sEXPORTED_FUNCTIONS=_main,_doomgeneric_Tick,_sprl_key,_sprl_mouse -o doom.mjs
```

## Prior art

Prior art: solderless.engineering also has an SP-1-controlled doom in the browser ("spoom1",
https://solderless.engineering/doom/). I only found it after starting this one, which was written
independently; no code from it is used here.
