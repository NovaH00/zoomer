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
- Right mouse button drag: Draw with the pen
- Shift + Right mouse button drag: Draw a measuring line with its pixel length
- Double-tap Space: Reset the view to the current screen
- Ctrl + Z: Undo the last drawing
- X: Clear all drawings
- Middle mouse button: Toggle light bulb effect
- The frame is yellow normally and green while you draw

Only one `zoomer` instance runs at a time. Starting `zoomer` again closes the current instance and opens a new one with a fresh screenshot.
