# zoomer

Inspire from Mr. Zozin's boomer: https://github.com/tsoding/boomer

# Build
```shell
cmake -S . -B build
cmake --build build -j4
```

The default build has no build type, so it is unoptimized.

## Release
```shell
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4

```
# Control
- Scroll wheel: Zoom in/out (zoom fully out to see all screens)
- Ctrl + Scroll wheel: Increase/decrease the spotlight size
- Left mouse button: Pan across the canvas
- Right mouse button drag: Draw with the pen
- Shift + Right mouse button drag: Draw a measuring line with its pixel length
- Double-tap Space: Reset the view to the current screen
- Ctrl + Z: Undo the last drawing
- X: Clear all drawings
- Middle mouse button: Toggle light bulb effect
- O: Start OCR rectangle selection. Drag over a region to OCR all text in it and show a selectable text overlay on top. Drag with the left mouse button over the overlay to select and copy text, click a line to copy the whole line, Ctrl+C copies the current selection, and Esc clears the overlay (or cancels the active rectangle selection).
- The frame is yellow normally, green while you draw, and cyan during OCR selection

Only one `zoomer` instance runs at a time. Starting `zoomer` again closes the current instance and opens a new one with a fresh screenshot.
