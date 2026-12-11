# VELOvis3

**VELOvis3** is an interactive three-dimensional event display for simulated
$B_s^0 \to \phi\phi$ decays in the LHCb VELO under Run 3 detector conditions.

The display combines reconstructed VELO hit positions, Monte Carlo particle
trajectories, and the Run 3 VELO module geometry, allowing each event to be
explored interactively from any viewpoint.

## Features

- interactive navigation through the event;
- independent hit, track, and detector layers;
- colouring by particle ID, charge, $p$, $p_T$, $\eta$, module, and decay origin;
- automatic legends and adjustable colour ranges;
- configurable background, transparency, point size, and track width;
- screenshot export in PNG, BMP, and QOI formats, optionally with a transparent background (PNG, QOI);
- automatic orbit around the vertical, beam, or horizontal axis, continuous or swinging, with adjustable speed, direction, pivot, and easing;
- video export in MP4 (H.264) and GIF formats, including seamlessly looping one-orbit clips;
- native desktop and browser versions.

Events are loaded from JSON files in `assets/events/`.

## Controls

| Input | Action |
|---|---|
| Left drag | Look around |
| Right or middle drag | Pan |
| Mouse wheel | Move in or out |
| `W`, `A`, `S`, `D`, `Q`, `E` | Move through the scene |
| Hold `Shift` | Precision movement |
| `O` | Start or stop the automatic orbit |
| `F9` | Start or stop recording a video |
| `F12` | Save a screenshot |

## Build

```sh
cmake -B build-desktop -S . -DCMAKE_BUILD_TYPE=Release
cmake --build build-desktop --config Release --parallel
```

For the browser build, configure the same project with Emscripten.

The display is built with [raylib](https://www.raylib.com/) and
[Dear ImGui](https://github.com/ocornut/imgui). Videos are encoded in-app with
[minih264](https://github.com/lieff/minih264),
[minimp4](https://github.com/lieff/minimp4), and
[gif-h](https://github.com/charlietangora/gif-h), so no external tools are
needed on desktop or in the browser.

Its native/WebAssembly application shell can also be reused as a template for
other scientific visualisation tools.

## Citation and licence

If VELOvis3 contributes to scientific work, please cite it using
[`CITATION.cff`](CITATION.cff).

VELOvis3 is distributed under the [Apache License 2.0](LICENSE).
