# Console Commands Reference

HinaWW registers its `mirv_*` commands directly into CS2's `CCvar` with native console **autosuggest / autocomplete** (type `mirv_` or `mirv_streams edit <name> ` to see live completions).

---

## Streams (`mirv_streams`)

```text
mirv_streams add <template> <name>
  Templates: normal, depth, matteEntity, playersMatte, weaponsMatte,
             viewModelMatte, world, particlesBlack, particlesWhite,
             hudBlack, hudWhite, baseFx

mirv_streams edit <name> [<option> [<value>]]
  Run without <option> to list all 27 available settings.

mirv_streams remove <name>
mirv_streams print
mirv_streams preview <name> | ""
mirv_streams previewEnd

mirv_streams record start
mirv_streams record end
mirv_streams record name "<directory>"
mirv_streams record startMovieWav 0|1
mirv_streams record campath enabled 0|1
mirv_streams record cam enabled 0|1
mirv_streams record screen enabled 0|1
mirv_streams record format tga|bmp         # OpenEXR depth via `edit <name> captureType depth*`

mirv_streams settings add ffmpeg <name> "<ffmpeg options>"
mirv_streams settings add sampler <name>
mirv_streams settings edit <name> ...
mirv_streams settings print
```

---

## Camera Paths (`mirv_campath`)

1-to-1 compatible with HLAE cubic / `sCubic` spline interpolation and XML format.

```text
mirv_campath add
mirv_campath enabled 0|1
mirv_campath hold 0|1
mirv_campath offset <seconds>|none
mirv_campath clear
mirv_campath remove <index>
mirv_campath print

mirv_campath select all|none|invert|add #<min> #<max>
mirv_campath edit start abs <time> | delta+<seconds> | delta-<seconds>
mirv_campath edit duration <seconds>
mirv_campath edit position <x|*> <y|*> <z|*>
mirv_campath edit fov <value>
mirv_campath edit interp position default|linear|cubic
mirv_campath edit interp rotation default|sLinear|sCubic
mirv_campath edit interp fov default|linear|cubic

mirv_campath save "<file.xml>"
mirv_campath load "<file.xml>"

mirv_campath draw enabled 0|1
mirv_campath draw keyAxis 0|1
mirv_campath draw keyCam 0|1
mirv_campath draw keyIndex <size>
```

---

## Free Camera (`mirv_input`)

```text
mirv_input camera                      // Enter free-camera mode (ESC exits)
mirv_input end                         // Exit free-camera mode
mirv_input position <x|*> <y|*> <z|*>
mirv_input angles <pitch|*> <yaw|*> <roll|*>
mirv_input fov <fov>
mirv_input cfg kSens|mSens|kMoveSpeed|mMove|speedBasis <val>
mirv_input mem store|use|remove|print|save|load ...
```

Default controls in `mirv_input camera` mode: `W/A/S/D` move, `Space/Ctrl` (or `R/F`) up/down, `Q/E` roll, mouse look, wheel FOV, `+/-` speed, `Home` reset, `Esc` exit.

---

## Camera Import/Export & FOV (`mirv_camio`, `mirv_fov`, `mirv_fov_scaling`)

```text
mirv_camio export start "<file.cam>"
mirv_camio export end
mirv_camio import start "<file.cam>"
mirv_camio import end

mirv_fov <value>|default
mirv_fov handleZoom enabled 0|1
mirv_fov handleZoom minUnzoomedFov <value>|current
mirv_fov_scaling default|none|alienSwarm|sdk2013Restricted
```

---

## Engine Fixes, Timing & Utilities

```text
mirv_fix shadowAtlasSpam 0|1           // Suppress CS2 [SceneSystem] shadow atlas spam (default: 1)
mirv_fix demoClock 0|1
mirv_fix time enabled 0|1 | factor <f> | framerate <f>
mirv_fix forceClInterpRatio 0|1
mirv_fix voiceUi 0|1

mirv_time mode curTime|resumePaused
mirv_time pausedTime <seconds>
mirv_skip tick <tick> | time <seconds>
mirv_cmd add|addAt|addTick|addAtTick|clear|print|enabled ...

mirv_cvar_unhide_all
mirv_cvar_unlock_sv_cheats
mirv_noflash default|<0..1>
mirv_endofmatch pause 0|1 | default
mirv_viewmodel enabled 0|1 | set <x> <y> <z> <fov> [<hand>] | default
mirv_info                              // Full diagnostic status (alias: hinaww_status)
```
