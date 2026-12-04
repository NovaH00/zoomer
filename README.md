# zoomer

Inspire from Mr. Zozin's boomer: https://github.com/tsoding/boomer

# Build
```shell
cmake -S . -B build
cmake --build build -j4
```

# Control
- Scroll wheel: Zoom in/out (zoom fully out to see all screens)
- Ctrl + Scroll wheel: Increase/decrease the spotlight size
- Left mouse button: Pan across the canvas
- D: Toggle draw mode (yellow frame = view mode, green frame = draw mode)
- In draw mode: Left drag draws with the pen
- In draw mode: Shift + Left drag draws a measuring line with its pixel length
- Ctrl + Z: Undo the last drawing
- X: Clear all drawings
- Right mouse button: Reset the view to the current screen
- Middle mouse button: Toggle light bulb effect

# TODO
- Make right mouse button draw thing instead of split into view mode and drawing mode
- Make double tapping space reset the view (replacing the old functionality of the right mouse button)
