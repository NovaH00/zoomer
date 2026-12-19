#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#include "stb_easy_font.h"
#include <ocr_pipeline/ocr_pipeline.hpp>
#include <text_detection/pp_ocrv6.hpp>
#include <text_recognition/pp_ocrv6.hpp>
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#include <SDL2/SDL.h>
#include <X11/Xlib.h>
#include <X11/extensions/Xrandr.h>
#include <gio/gio.h>
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <format>
#include <future>
#include <memory>
#include <print>
#include <string>
#include <utility>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>
#include <vector>

struct MonitorInfo {
    int x = 0;
    int y = 0;
    int width = 1920;
    int height = 1080;
    bool primary = false;
};

struct DesktopLayout {
    std::vector<MonitorInfo> monitors;
    int x = 0;
    int y = 0;
    int width = 1920;
    int height = 1080;
    int primaryIndex = 0;
};

DesktopLayout getDesktopLayout() {
    DesktopLayout layout;
    Display* dpy = XOpenDisplay(nullptr);
    if (!dpy) {
        layout.monitors.push_back({ 0, 0, 1920, 1080, true });
        return layout;
    }

    Window root = DefaultRootWindow(dpy);
    int count = 0;
    XRRMonitorInfo* monitors = XRRGetMonitors(dpy, root, True, &count);
    if (monitors && count > 0) {
        int maxX = 0;
        int maxY = 0;
        bool first = true;
        for (int i = 0; i < count; ++i) {
            MonitorInfo m;
            m.x = monitors[i].x;
            m.y = monitors[i].y;
            m.width = monitors[i].width;
            m.height = monitors[i].height;
            m.primary = monitors[i].primary != 0;
            if (m.primary) {
                layout.primaryIndex = static_cast<int>(layout.monitors.size());
            }
            layout.monitors.push_back(m);

            if (first) {
                layout.x = m.x;
                layout.y = m.y;
                maxX = m.x + m.width;
                maxY = m.y + m.height;
                first = false;
            } else {
                layout.x = std::min(layout.x, m.x);
                layout.y = std::min(layout.y, m.y);
                maxX = std::max(maxX, m.x + m.width);
                maxY = std::max(maxY, m.y + m.height);
            }
        }
        layout.width = maxX - layout.x;
        layout.height = maxY - layout.y;
        XRRFreeMonitors(monitors);
    }
    XCloseDisplay(dpy);

    if (layout.monitors.empty()) {
        layout.monitors.push_back({ 0, 0, 1920, 1080, true });
        layout.x = 0;
        layout.y = 0;
        layout.width = 1920;
        layout.height = 1080;
        layout.primaryIndex = 0;
    }
    return layout;
}

enum class DrawTool {
    Pen,
    Measure,
};

struct Drawing {
    DrawTool tool = DrawTool::Pen;
    std::vector<SDL_FPoint> points;  // canvas (screenshot) pixels
};

// Recognized text line overlaid on the screenshot in canvas coordinates.
struct OcrOverlayLine {
    std::array<SDL_FPoint, 4> quad{};  // TL, TR, BR, BL
    std::vector<std::string> chars;    // selectable units (UTF-8 aware)
    std::string text;
    std::string display;               // ASCII text drawn by stb_easy_font
    std::vector<float> charBounds;     // normalized x edges, size chars+1
};

struct OcrTextLayout {
    SDL_FRect boxRect{};   // screen-space bounding box of the OCR quad
    SDL_FRect textRect{};  // screen-space rect where display text is drawn
    float scale = 1.0f;
};

static std::vector<std::string> splitUtf8Chars(const std::string& text) {
    std::vector<std::string> chars;
    for (std::size_t i = 0; i < text.size();) {
        const unsigned char lead = static_cast<unsigned char>(text[i]);
        std::size_t len = 1;
        if ((lead & 0xE0) == 0xC0) len = 2;
        else if ((lead & 0xF0) == 0xE0) len = 3;
        else if ((lead & 0xF8) == 0xF0) len = 4;
        if (i + len > text.size()) len = 1;
        chars.push_back(text.substr(i, len));
        i += len;
    }
    return chars;
}

static std::string ocrDisplayText(const OcrOverlayLine& line) {
    std::string display;
    display.reserve(line.chars.size());
    for (const std::string& ch : line.chars) {
        if (ch.size() == 1 && ch[0] >= 0x20 && ch[0] < 0x7F) {
            display.push_back(ch[0]);
        } else {
            display.push_back('?');
        }
    }
    return display;
}

static std::vector<float> buildCharBounds(const std::string& display) {
    std::vector<float> bounds;
    bounds.reserve(display.size() + 1);
    bounds.push_back(0.0f);
    float total = 0.0f;
    for (char c : display) {
        char single[2] = { c, '\0' };
        total += static_cast<float>(stb_easy_font_width(single));
        bounds.push_back(total);
    }
    if (total <= 0.0f) {
        const int count = static_cast<int>(display.size());
        bounds.clear();
        for (int i = 0; i <= count; ++i) {
            bounds.push_back(static_cast<float>(i) / static_cast<float>(std::max(1, count)));
        }
    } else {
        for (float& b : bounds) {
            b /= total;
        }
    }
    return bounds;
}

// Draw a thick line as two triangles. Uses SDL_RenderGeometry, no extra deps.
static void drawThickLine(SDL_Renderer* renderer, float x0, float y0, float x1, float y1,
                          float thickness, SDL_Color color) {
    const float dx = x1 - x0;
    const float dy = y1 - y0;
    const float len = std::sqrt(dx * dx + dy * dy);
    if (len < 0.0001f) return;

    const float nx = -dy / len * thickness * 0.5f;
    const float ny = dx / len * thickness * 0.5f;

    const SDL_Vertex vertices[6] = {
        { { x0 + nx, y0 + ny }, color, { 0.0f, 0.0f } },
        { { x1 + nx, y1 + ny }, color, { 0.0f, 0.0f } },
        { { x1 - nx, y1 - ny }, color, { 0.0f, 0.0f } },
        { { x0 + nx, y0 + ny }, color, { 0.0f, 0.0f } },
        { { x1 - nx, y1 - ny }, color, { 0.0f, 0.0f } },
        { { x0 - nx, y0 - ny }, color, { 0.0f, 0.0f } },
    };
    SDL_RenderGeometry(renderer, nullptr, vertices, 6, nullptr, 0);
}

// Draw text with stb_easy_font, scaled around (x, y). Returns the drawn width.
static float drawTextScaled(SDL_Renderer* renderer, float x, float y, const char* text,
                            SDL_Color color, float scale) {
    const std::size_t len = std::strlen(text);
    std::vector<char> buffer(len * 400 + 1024);
    unsigned char rgba[4] = { color.r, color.g, color.b, color.a };
    const int quads = stb_easy_font_print(
        0.0f, 0.0f, const_cast<char*>(text), rgba, buffer.data(),
        static_cast<int>(buffer.size()));

    std::vector<SDL_Vertex> vertices;
    vertices.reserve(static_cast<std::size_t>(quads) * 6);
    for (int q = 0; q < quads; ++q) {
        SDL_Vertex quad[4];
        for (int v = 0; v < 4; ++v) {
            const char* src = buffer.data() + (static_cast<std::size_t>(q) * 4 + v) * 16;
            float vx = 0.0f;
            float vy = 0.0f;
            std::memcpy(&vx, src + 0, sizeof(float));
            std::memcpy(&vy, src + 4, sizeof(float));
            quad[v].position = SDL_FPoint{ x + vx * scale, y + vy * scale };
            quad[v].color = color;
            quad[v].tex_coord = SDL_FPoint{ 0.0f, 0.0f };
        }
        vertices.push_back(quad[0]);
        vertices.push_back(quad[1]);
        vertices.push_back(quad[2]);
        vertices.push_back(quad[0]);
        vertices.push_back(quad[2]);
        vertices.push_back(quad[3]);
    }

    if (!vertices.empty()) {
        SDL_RenderGeometry(renderer, nullptr, vertices.data(),
                           static_cast<int>(vertices.size()), nullptr, 0);
    }
    return static_cast<float>(stb_easy_font_width(const_cast<char*>(text))) * scale;
}

// Direct GNOME Shell D-Bus screenshot: captures area directly via compositor in ~90ms
bool captureScreenGNOME(int x, int y, int width, int height, const char* outPath) {
    GError* error = nullptr;
    GDBusConnection* conn = g_bus_get_sync(G_BUS_TYPE_SESSION, nullptr, &error);
    if (!conn) {
        if (error) g_error_free(error);
        return false;
    }

    // 1. Request well-known name org.gnome.Screenshot
    GVariant* res = g_dbus_connection_call_sync(
        conn,
        "org.freedesktop.DBus",
        "/org/freedesktop/DBus",
        "org.freedesktop.DBus",
        "RequestName",
        g_variant_new("(su)", "org.gnome.Screenshot", 4),
        G_VARIANT_TYPE("(u)"),
        G_DBUS_CALL_FLAGS_NONE,
        1000,
        nullptr,
        &error
    );
    if (!res) {
        if (error) g_error_free(error);
        g_object_unref(conn);
        return false;
    }
    g_variant_unref(res);

    // 2. Call ScreenshotArea directly on GNOME Shell
    res = g_dbus_connection_call_sync(
        conn,
        "org.gnome.Shell.Screenshot",
        "/org/gnome/Shell/Screenshot",
        "org.gnome.Shell.Screenshot",
        "ScreenshotArea",
        g_variant_new("(iiiibs)", x, y, width, height, FALSE, outPath),
        G_VARIANT_TYPE("(bs)"),
        G_DBUS_CALL_FLAGS_NONE,
        3000,
        nullptr,
        &error
    );

    if (!res) {
        if (error) g_error_free(error);
        g_object_unref(conn);
        return false;
    }

    gboolean success = FALSE;
    const gchar* usedFilename = nullptr;
    g_variant_get(res, "(b&s)", &success, &usedFilename);
    g_variant_unref(res);
    g_object_unref(conn);

    return (success == TRUE);
}

// ---------------------------------------------------------------------------
// Single-instance guard
// ---------------------------------------------------------------------------

namespace {

volatile std::sig_atomic_t quitRequested = 0;

extern "C" void onQuitSignal(int) {
    quitRequested = 1;
}

std::string instanceLockPath() {
    const char* runtimeDir = std::getenv("XDG_RUNTIME_DIR");
    const std::string dir = (runtimeDir && runtimeDir[0] != '\0') ? runtimeDir : "/tmp";
    return dir + "/zoomer-" + std::to_string(::getuid()) + ".lock";
}

bool writeLockPid(int fd) {
    const std::string text = std::to_string(::getpid()) + "\n";
    if (::ftruncate(fd, 0) != 0) {
        return false;
    }
    if (::lseek(fd, 0, SEEK_SET) < 0) {
        return false;
    }
    return ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
}

// Returns a locked file descriptor, or -1 on failure. If another instance
// holds the lock, this function asks it to quit and waits for it to exit.
int acquireInstanceLock() {
    const std::string path = instanceLockPath();
    const int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC | O_NOFOLLOW, 0600);
    if (fd < 0) {
        std::println(stderr, "Cannot open lock file {}: {}", path, std::strerror(errno));
        return -1;
    }

    struct stat lockStat {};
    if (::fstat(fd, &lockStat) != 0 || !S_ISREG(lockStat.st_mode) ||
        lockStat.st_uid != ::getuid()) {
        std::println(stderr, "Invalid lock file {}", path);
        ::close(fd);
        return -1;
    }

    if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
        writeLockPid(fd);
        return fd;
    }
    if (errno != EWOULDBLOCK) {
        std::println(stderr, "Cannot lock {}: {}", path, std::strerror(errno));
        ::close(fd);
        return -1;
    }

    char buffer[32] = {};
    const ssize_t count = ::pread(fd, buffer, sizeof(buffer) - 1, 0);
    pid_t otherPid = 0;
    if (count > 0) {
        otherPid = static_cast<pid_t>(std::strtol(buffer, nullptr, 10));
    }
    if (otherPid > 1) {
        ::kill(otherPid, SIGTERM);
    }

    // Give the old instance two seconds to quit.
    for (int i = 0; i < 40; ++i) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            writeLockPid(fd);
            return fd;
        }
        ::usleep(50 * 1000);
    }

    // It did not quit. Force it out and wait one more second.
    if (otherPid > 1) {
        ::kill(otherPid, SIGKILL);
    }
    for (int i = 0; i < 20; ++i) {
        if (::flock(fd, LOCK_EX | LOCK_NB) == 0) {
            writeLockPid(fd);
            return fd;
        }
        ::usleep(50 * 1000);
    }

    std::println(stderr, "Another zoomer instance is still running");
    ::close(fd);
    return -1;
}

} // namespace

int main(int argc, char* argv[]) {
    stb_easy_font_spacing(0.0f);

    const int instanceLockFd = acquireInstanceLock();
    if (instanceLockFd < 0) {
        return 1;
    }

    // The new instance replaces the old one through SIGTERM. Quit gracefully
    // so the window closes and the screenshot texture is released.
    std::signal(SIGTERM, onQuitSignal);
    std::signal(SIGINT, onQuitSignal);

    DesktopLayout layout = getDesktopLayout();
    const char* tmpPath = "/dev/shm/zoomer_shot.png";

    // 1. Fast capture: one GNOME Shell D-Bus call over the full monitor layout
    if (!captureScreenGNOME(layout.x, layout.y, layout.width, layout.height, tmpPath)) {
        // Fallback: gnome-screenshot CLI if D-Bus is unavailable
        std::string cmd = std::string("gnome-screenshot -f ") + tmpPath;
        if (std::system(cmd.c_str()) != 0) {
            std::println(stderr, "Screenshot failed");
            return 1;
        }
    }

    // 2. Decode PNG directly from RAM
    int fullW, fullH, channels;
    unsigned char* pixels = stbi_load(tmpPath, &fullW, &fullH, &channels, 4);
    std::remove(tmpPath);
    if (!pixels) {
        std::println(stderr, "Failed to load screenshot: {}", stbi_failure_reason());
        return 1;
    }

    if (SDL_Init(SDL_INIT_VIDEO) != 0) {
        std::println(stderr, "SDL_Init error: {}", SDL_GetError());
        stbi_image_free(pixels);
        return 1;
    }

    // 3. Open fullscreen window on the target monitor (defaults to primary)
    int displayIndex = layout.primaryIndex;
    if (argc >= 2) {
        try {
            displayIndex = std::stoi(argv[1]);
        } catch (...) {
            displayIndex = layout.primaryIndex;
        }
    }
    displayIndex = std::clamp(displayIndex, 0, static_cast<int>(layout.monitors.size()) - 1);
    const MonitorInfo& view = layout.monitors[displayIndex];

    SDL_Window* window = SDL_CreateWindow(
        "Viewer",
        SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex),
        SDL_WINDOWPOS_CENTERED_DISPLAY(displayIndex),
        0, 0,
        SDL_WINDOW_FULLSCREEN_DESKTOP
    );

    // Disable VSYNC buffering to eliminate swapchain lag between hardware cursor and rendered frames
    SDL_SetHint(SDL_HINT_RENDER_VSYNC, "0");
    SDL_Renderer* renderer = SDL_CreateRenderer(window, -1, SDL_RENDERER_ACCELERATED);
    SDL_GL_SetSwapInterval(0);
    SDL_RenderSetLogicalSize(renderer, view.width, view.height);

    SDL_SetHint(SDL_HINT_RENDER_SCALE_QUALITY, "linear");
    SDL_Texture* texture = SDL_CreateTexture(
        renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, fullW, fullH
    );
    SDL_SetTextureScaleMode(texture, SDL_ScaleModeLinear);
    SDL_UpdateTexture(texture, nullptr, pixels, fullW * 4);
    // Keep `pixels` alive for OCR crops of the original screenshot.

    // 4. Create dimming mask texture: immediate sharp cutoff between clear circle and dimmed region
    const int SPOT_SIZE = 1024;
    const float center = (SPOT_SIZE - 1) * 0.5f;
    const float R_cutoff = center - 2.0f;

    SDL_Texture* dimMaskTexture = SDL_CreateTexture(
        renderer, SDL_PIXELFORMAT_RGBA32, SDL_TEXTUREACCESS_STATIC, SPOT_SIZE, SPOT_SIZE
    );
    SDL_SetTextureBlendMode(dimMaskTexture, SDL_BLENDMODE_BLEND);
    SDL_SetTextureScaleMode(dimMaskTexture, SDL_ScaleModeLinear);

    std::vector<Uint8> maskPixels(SPOT_SIZE * SPOT_SIZE * 4);

    for (int y = 0; y < SPOT_SIZE; ++y) {
        for (int x = 0; x < SPOT_SIZE; ++x) {
            float dx = static_cast<float>(x) - center;
            float dy = static_cast<float>(y) - center;
            float dist = std::sqrt(dx * dx + dy * dy);
            int idx = (y * SPOT_SIZE + x) * 4;

            // Immediate sharp cutoff: inside is 100% clear (0), outside is 100% dimmed (255)
            float alpha = 0.0f;
            if (dist < R_cutoff - 0.5f) {
                alpha = 0.0f;
            } else if (dist <= R_cutoff + 0.5f) {
                alpha = (dist - (R_cutoff - 0.5f)) * 255.0f;
            } else {
                alpha = 255.0f;
            }

            maskPixels[idx + 0] = 0;
            maskPixels[idx + 1] = 0;
            maskPixels[idx + 2] = 0;
            maskPixels[idx + 3] = static_cast<Uint8>(std::clamp(alpha, 0.0f, 255.0f));
        }
    }
    SDL_UpdateTexture(dimMaskTexture, nullptr, maskPixels.data(), SPOT_SIZE * 4);

    // 5. Canvas = bounding box of all monitors. The capture holds every monitor at
    //    its real position, with black where no monitor exists.
    const float canvasW = static_cast<float>(layout.width);
    const float canvasH = static_cast<float>(layout.height);
    const float viewW = static_cast<float>(view.width);
    const float viewH = static_cast<float>(view.height);

    // Zoom is logical screen pixels per canvas pixel. 1.0 = native size.
    const float fitZoom = std::min(viewW / canvasW, viewH / canvasH);

    // Start at 1:1, aligned with the monitor the window opens on.
    const float homeOffX = -static_cast<float>(view.x - layout.x);
    const float homeOffY = -static_cast<float>(view.y - layout.y);

    // Let the user pan this far past the canvas edge, then stop.
    const float PAN_MARGIN_X = viewW * 0.25f;
    const float PAN_MARGIN_Y = viewH * 0.25f;

    auto clampPan = [](float off, float viewSize, float renderedSize, float margin) {
        const float lo = viewSize - margin - renderedSize;
        const float hi = margin;
        if (lo > hi) {
            // Canvas is smaller than the window: keep it centered.
            return (viewSize - renderedSize) * 0.5f;
        }
        return std::clamp(off, lo, hi);
    };
    auto clampOffX = [&](float off, float zoom) {
        return clampPan(off, viewW, canvasW * zoom, PAN_MARGIN_X);
    };
    auto clampOffY = [&](float off, float zoom) {
        return clampPan(off, viewH, canvasH * zoom, PAN_MARGIN_Y);
    };

    // Zoom and pan state
    float currentZoom = 1.0f;
    float targetZoom = 1.0f;
    float currentOffX = homeOffX;
    float currentOffY = homeOffY;
    float targetOffX = homeOffX;
    float targetOffY = homeOffY;

    // Lightbulb spotlight state
    const float MAX_DIM_ALPHA = 0.72f;
    bool spotlightOn = false;
    bool forceSpotlightOff = false;
    float spotlightRadius = viewH * 0.22f;

    // Direct X11 pointer querying for zero-latency cursor tracking
    Display* xDisplay = XOpenDisplay(nullptr);
    Window xRoot = xDisplay ? DefaultRootWindow(xDisplay) : 0;

    float cursorLogicalX = viewW * 0.5f;
    float cursorLogicalY = viewH * 0.5f;

    auto updateLiveCursor = [&]() {
        if (xDisplay) {
            Window r_ret, c_ret;
            int rx = 0, ry = 0, wx = 0, wy = 0;
            unsigned int mask = 0;
            if (XQueryPointer(xDisplay, xRoot, &r_ret, &c_ret, &rx, &ry, &wx, &wy, &mask)) {
                cursorLogicalX = static_cast<float>(rx - view.x);
                cursorLogicalY = static_cast<float>(ry - view.y);
                cursorLogicalX = std::clamp(cursorLogicalX, 0.0f, viewW);
                cursorLogicalY = std::clamp(cursorLogicalY, 0.0f, viewH);
                return;
            }
        }
        int winX = 0, winY = 0;
        SDL_GetMouseState(&winX, &winY);
        float mx = static_cast<float>(winX);
        float my = static_cast<float>(winY);
        SDL_RenderWindowToLogical(renderer, winX, winY, &mx, &my);
        cursorLogicalX = std::clamp(mx, 0.0f, viewW);
        cursorLogicalY = std::clamp(my, 0.0f, viewH);
    };

    updateLiveCursor();

    bool isDragging = false;
    Uint64 lastSpacePress = 0;
    constexpr Uint64 DOUBLE_TAP_MS = 350;

    // Annotation state. Points live in canvas space so drawings follow zoom/pan.
    std::vector<Drawing> drawings;
    Drawing activeDrawing;
    bool isDrawing = false;
    SDL_Cursor* arrowCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_ARROW);
    SDL_Cursor* crosshairCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_CROSSHAIR);

    const SDL_Color ANNOTATION_COLOR = { 255, 59, 48, 255 };
    const SDL_Color LABEL_TEXT_COLOR = { 255, 255, 255, 255 };
    const float ANNOTATION_THICKNESS = 2.5f;

    auto screenToWorld = [&](float sx, float sy) {
        return SDL_FPoint{ (sx - currentOffX) / currentZoom,
                           (sy - currentOffY) / currentZoom };
    };
    auto worldToScreen = [&](const SDL_FPoint& p) {
        return SDL_FPoint{ currentOffX + p.x * currentZoom,
                           currentOffY + p.y * currentZoom };
    };

    // OCR state. Load the models in the background so the window stays snappy
    // at startup; a missing model simply disables OCR.
    std::unique_ptr<ppcpp::OcrPipeline> ocrPipeline;
    std::future<std::unique_ptr<ppcpp::OcrPipeline>> ocrLoadFuture;
    bool ocrLoadDone = false;
    bool pendingOcrStart = false;
    try {
        ocrLoadFuture = std::async(std::launch::async, []() {
            // Keep ppcpp's default thread counts: more threads made model
            // initialization and the recognizer noticeably slower.
            const ppcpp::ModelConfig modelConfig;
            const ppcpp::OcrPipelineConfig pipelineConfig;
            return std::make_unique<ppcpp::OcrPipeline>(
                std::make_unique<ppcpp::PPOCRv6TextDetection>(
                    ppcpp::PPOCRv6TDVariant::SMALL, modelConfig),
                std::make_unique<ppcpp::PPOCRv6TextRecognition>(
                    ppcpp::PPOCRv6TRVariant::SMALL, modelConfig),
                pipelineConfig
            );
        });
    } catch (const std::exception& error) {
        ocrLoadDone = true;
        std::println(stderr, "OCR unavailable: {}", error.what());
    }

    auto pollOcrLoad = [&]() -> bool {
        if (ocrLoadDone) return ocrPipeline != nullptr;
        if (!ocrLoadFuture.valid() ||
            ocrLoadFuture.wait_for(std::chrono::milliseconds(0)) !=
                std::future_status::ready) {
            return false;
        }
        try {
            ocrPipeline = ocrLoadFuture.get();
        } catch (const std::exception& error) {
            ocrPipeline.reset();
            std::println(stderr, "OCR unavailable: {}", error.what());
        }
        ocrLoadDone = true;
        return ocrPipeline != nullptr;
    };

    bool ocrMode = false;
    bool ocrSelecting = false;
    SDL_FPoint ocrStart{};
    SDL_FPoint ocrEnd{};
    std::vector<OcrOverlayLine> ocrOverlay;
    bool ocrTextSelecting = false;
    bool ocrSelectionDragged = false;
    bool ocrHasSelection = false;
    int ocrSelAnchorLine = 0;
    int ocrSelAnchorChar = 0;
    int ocrSelCurrentLine = 0;
    int ocrSelCurrentChar = 0;
    int ocrHoverLine = -1;
    SDL_Cursor* ibeamCursor = SDL_CreateSystemCursor(SDL_SYSTEM_CURSOR_IBEAM);
    std::string statusText;
    Uint64 statusUntil = 0;

    auto clearOcrSelection = [&]() {
        ocrHasSelection = false;
        ocrTextSelecting = false;
        ocrSelectionDragged = false;
        ocrHoverLine = -1;
    };
    auto clearOcrOverlay = [&]() {
        ocrOverlay.clear();
        clearOcrSelection();
    };
    auto setStatus = [&](std::string text, Uint64 durationMs = 2500) {
        statusText = std::move(text);
        statusUntil = SDL_GetTicks64() + durationMs;
    };
    auto cancelOcr = [&]() {
        ocrMode = false;
        ocrSelecting = false;
        clearOcrOverlay();
        statusText.clear();
        statusUntil = 0;
        if (arrowCursor) {
            SDL_SetCursor(arrowCursor);
        }
    };
    auto beginOcrSelection = [&]() {
        // Freeze the current view so selection maps cleanly to canvas pixels.
        currentZoom = targetZoom;
        currentOffX = targetOffX;
        currentOffY = targetOffY;
        spotlightOn = false;
        clearOcrOverlay();
        ocrMode = true;
        ocrSelecting = false;
        setStatus("Drag to select text", 1800);
        if (crosshairCursor) {
            SDL_SetCursor(crosshairCursor);
        }
    };
    auto clampToCanvas = [&](SDL_FPoint p) {
        p.x = std::clamp(p.x, 0.0f, canvasW);
        p.y = std::clamp(p.y, 0.0f, canvasH);
        return p;
    };

    auto computeOcrTextLayout = [&](const OcrOverlayLine& line) -> OcrTextLayout {
        SDL_FPoint screenQuad[4];
        for (int k = 0; k < 4; ++k) {
            screenQuad[k] = worldToScreen(line.quad[k]);
        }
        float minX = screenQuad[0].x;
        float minY = screenQuad[0].y;
        float maxX = screenQuad[0].x;
        float maxY = screenQuad[0].y;
        for (int k = 1; k < 4; ++k) {
            minX = std::min(minX, screenQuad[k].x);
            minY = std::min(minY, screenQuad[k].y);
            maxX = std::max(maxX, screenQuad[k].x);
            maxY = std::max(maxY, screenQuad[k].y);
        }

        OcrTextLayout layout;
        layout.boxRect = SDL_FRect{ minX, minY, maxX - minX, maxY - minY };
        layout.textRect = layout.boxRect;

        if (line.display.empty()) {
            layout.textRect.w = 0.0f;
            layout.textRect.h = 0.0f;
            return layout;
        }

        const int baseW = stb_easy_font_width(
            const_cast<char*>(line.display.c_str()));
        const int baseH = stb_easy_font_height(
            const_cast<char*>(line.display.c_str()));
        if (baseW <= 0 || baseH <= 0) {
            layout.textRect.w = 0.0f;
            layout.textRect.h = 0.0f;
            return layout;
        }

        const float maxScaleW =
            layout.boxRect.w * 0.92f / static_cast<float>(baseW);
        const float maxScaleH =
            layout.boxRect.h * 0.72f / 8.0f;
        layout.scale = std::clamp(
            std::min(maxScaleW, maxScaleH), 0.5f, 4.0f);
        const float textW = static_cast<float>(baseW) * layout.scale;
        const float lineH = static_cast<float>(baseH) * layout.scale;
        layout.textRect = SDL_FRect{
            layout.boxRect.x + (layout.boxRect.w - textW) * 0.5f,
            layout.boxRect.y + (layout.boxRect.h - lineH) * 0.5f,
            textW,
            lineH
        };
        return layout;
    };

    auto findOcrLine = [&](SDL_FPoint screenPoint, int& lineIdx, int& charIdx,
                           bool allowNearest) {
        if (ocrOverlay.empty()) return false;

        auto assignChar = [&](int index, float screenX) {
            const OcrOverlayLine& line = ocrOverlay[index];
            const int count = static_cast<int>(line.chars.size());
            if (count <= 0) return;
            const OcrTextLayout layout = computeOcrTextLayout(line);
            const float width = std::max(layout.textRect.w, 1e-4f);
            const float u = std::clamp(
                (screenX - layout.textRect.x) / width, 0.0f, 0.999999f);
            lineIdx = index;
            if (static_cast<int>(line.charBounds.size()) == count + 1) {
                auto it = std::upper_bound(
                    line.charBounds.begin(), line.charBounds.end(), u);
                int idx = static_cast<int>(it - line.charBounds.begin()) - 1;
                charIdx = std::clamp(idx, 0, count - 1);
            } else {
                charIdx = std::clamp(
                    static_cast<int>(std::floor(u * count)), 0, count - 1);
            }
        };

        for (int i = 0; i < static_cast<int>(ocrOverlay.size()); ++i) {
            if (ocrOverlay[i].chars.empty()) continue;
            const OcrTextLayout layout = computeOcrTextLayout(ocrOverlay[i]);
            const SDL_FRect& box = layout.boxRect;
            if (screenPoint.x >= box.x && screenPoint.x <= box.x + box.w &&
                screenPoint.y >= box.y && screenPoint.y <= box.y + box.h) {
                assignChar(i, screenPoint.x);
                return true;
            }
        }
        if (!allowNearest) return false;

        int bestLine = -1;
        float bestDist = 1e30f;
        for (int i = 0; i < static_cast<int>(ocrOverlay.size()); ++i) {
            if (ocrOverlay[i].chars.empty()) continue;
            const OcrTextLayout layout = computeOcrTextLayout(ocrOverlay[i]);
            const SDL_FRect& box = layout.boxRect;
            const float nearestX = std::clamp(screenPoint.x, box.x, box.x + box.w);
            const float nearestY = std::clamp(screenPoint.y, box.y, box.y + box.h);
            const float dx = nearestX - screenPoint.x;
            const float dy = nearestY - screenPoint.y;
            const float dist = dx * dx + dy * dy;
            if (dist < bestDist) {
                bestDist = dist;
                bestLine = i;
            }
        }
        if (bestLine < 0) return false;
        assignChar(bestLine, screenPoint.x);
        return true;
    };
    auto normalizedOcrSelection = [&](int& startLine, int& startChar,
                                      int& endLine, int& endChar) {
        startLine = ocrSelAnchorLine;
        startChar = ocrSelAnchorChar;
        endLine = ocrSelCurrentLine;
        endChar = ocrSelCurrentChar;
        if (endLine < startLine ||
            (endLine == startLine && endChar < startChar)) {
            std::swap(startLine, endLine);
            std::swap(startChar, endChar);
        }
    };
    auto isOcrCharSelected = [&](int lineIdx, int charIdx) {
        if (!ocrHasSelection) return false;
        int startLine = 0, startChar = 0, endLine = 0, endChar = 0;
        normalizedOcrSelection(startLine, startChar, endLine, endChar);
        const bool afterStart = lineIdx > startLine ||
            (lineIdx == startLine && charIdx >= startChar);
        const bool beforeEnd = lineIdx < endLine ||
            (lineIdx == endLine && charIdx <= endChar);
        return afterStart && beforeEnd;
    };
    auto ocrSelectionText = [&]() {
        std::string out;
        if (!ocrHasSelection || ocrOverlay.empty()) return out;
        int startLine = 0, startChar = 0, endLine = 0, endChar = 0;
        normalizedOcrSelection(startLine, startChar, endLine, endChar);
        for (int li = startLine; li <= endLine; ++li) {
            if (li < 0 || li >= static_cast<int>(ocrOverlay.size())) continue;
            const auto& chars = ocrOverlay[li].chars;
            if (chars.empty()) {
                if (li != endLine) out.push_back('\n');
                continue;
            }
            int from = (li == startLine) ? startChar : 0;
            int to = (li == endLine) ? endChar
                                     : static_cast<int>(chars.size()) - 1;
            from = std::clamp(from, 0, static_cast<int>(chars.size()) - 1);
            to = std::clamp(to, 0, static_cast<int>(chars.size()) - 1);
            for (int ci = from; ci <= to; ++ci) {
                out += chars[ci];
            }
            if (li != endLine) out.push_back('\n');
        }
        return out;
    };
    auto copyOcrSelection = [&]() {
        const std::string selected = ocrSelectionText();
        if (selected.empty()) return;
        if (SDL_SetClipboardText(selected.c_str()) != 0) {
            setStatus("Clipboard error");
            return;
        }
        std::println("OCR selected: {}", selected);
        std::string preview = selected;
        for (char& c : preview) {
            if (c == '\n' || c == '\r') c = ' ';
        }
        if (preview.size() > 60) {
            preview = preview.substr(0, 57) + "...";
        }
        setStatus(std::format("Copied: {}", preview));
    };

    auto runOcr = [&](int x0, int y0, int x1, int y1) {
        if (!ocrPipeline) {
            setStatus("OCR unavailable");
            return;
        }
        const int w = x1 - x0;
        const int h = y1 - y0;
        if (w < 2 || h < 2) {
            setStatus("Selection too small");
            return;
        }

        try {
            cv::Mat rgba(h, w, CV_8UC4);
            for (int row = 0; row < h; ++row) {
                const unsigned char* src = pixels +
                    ((static_cast<std::size_t>(y0 + row) * fullW + x0) * 4);
                std::memcpy(rgba.ptr(row), src, static_cast<std::size_t>(w) * 4);
            }
            cv::Mat bgr;
            cv::cvtColor(rgba, bgr, cv::COLOR_RGBA2BGR);

            const ppcpp::OcrResult result = ocrPipeline->predict(bgr);
            clearOcrOverlay();
            const float toCanvasX = canvasW / static_cast<float>(fullW);
            const float toCanvasY = canvasH / static_cast<float>(fullH);
            auto toCanvas = [&](const ppcpp::ImagePoint& p) -> SDL_FPoint {
                return SDL_FPoint{
                    (static_cast<float>(x0) + p.x) * toCanvasX,
                    (static_cast<float>(y0) + p.y) * toCanvasY
                };
            };

            for (const ppcpp::OcrLine& line : result.lines) {
                if (line.text.empty()) continue;
                OcrOverlayLine overlay;
                overlay.quad = {
                    toCanvas(line.box.top_left),
                    toCanvas(line.box.top_right),
                    toCanvas(line.box.bottom_right),
                    toCanvas(line.box.bottom_left),
                };
                overlay.text = line.text;
                if (!line.tokens.empty()) {
                    overlay.chars.reserve(line.tokens.size());
                    for (const ppcpp::RecognizedToken& token : line.tokens) {
                        overlay.chars.push_back(token.token);
                    }
                }
                if (overlay.chars.empty()) {
                    overlay.chars = splitUtf8Chars(line.text);
                }
                overlay.display = ocrDisplayText(overlay);
                overlay.charBounds = buildCharBounds(overlay.display);
                ocrOverlay.push_back(std::move(overlay));
            }

            if (ocrOverlay.empty()) {
                setStatus("No text found");
                return;
            }
            std::println("OCR: {} lines", ocrOverlay.size());
            setStatus(
                std::format("OCR: {} lines - drag over text to select", ocrOverlay.size()),
                3500);
        } catch (const std::exception& error) {
            clearOcrOverlay();
            std::println(stderr, "OCR failed: {}", error.what());
            setStatus("OCR failed");
        }
    };
    auto runOcrSelection = [&]() {
        const float minX = std::clamp(std::min(ocrStart.x, ocrEnd.x), 0.0f, canvasW);
        const float maxX = std::clamp(std::max(ocrStart.x, ocrEnd.x), 0.0f, canvasW);
        const float minY = std::clamp(std::min(ocrStart.y, ocrEnd.y), 0.0f, canvasH);
        const float maxY = std::clamp(std::max(ocrStart.y, ocrEnd.y), 0.0f, canvasH);
        const float scaleX = static_cast<float>(fullW) / canvasW;
        const float scaleY = static_cast<float>(fullH) / canvasH;
        const int x0 = std::clamp(static_cast<int>(std::lround(minX * scaleX)),
                                  0, fullW - 1);
        const int y0 = std::clamp(static_cast<int>(std::lround(minY * scaleY)),
                                  0, fullH - 1);
        const int x1 = std::clamp(static_cast<int>(std::lround(maxX * scaleX)),
                                  x0 + 1, fullW);
        const int y1 = std::clamp(static_cast<int>(std::lround(maxY * scaleY)),
                                  y0 + 1, fullH);
        runOcr(x0, y0, x1, y1);
    };

    auto finishStroke = [&]() {
        if (activeDrawing.tool == DrawTool::Measure) {
            if (activeDrawing.points.size() >= 2) {
                const SDL_FPoint& a = activeDrawing.points[0];
                const SDL_FPoint& b = activeDrawing.points[1];
                if (std::hypot(b.x - a.x, b.y - a.y) >= 0.5f) {
                    drawings.push_back(activeDrawing);
                }
            }
        } else if (activeDrawing.points.size() >= 2) {
            drawings.push_back(activeDrawing);
        }
        activeDrawing.points.clear();
    };

    auto drawDrawing = [&](const Drawing& drawing) {
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);

        if (drawing.tool == DrawTool::Pen) {
            for (std::size_t i = 1; i < drawing.points.size(); ++i) {
                const SDL_FPoint a = worldToScreen(drawing.points[i - 1]);
                const SDL_FPoint b = worldToScreen(drawing.points[i]);
                drawThickLine(renderer, a.x, a.y, b.x, b.y, ANNOTATION_THICKNESS,
                              ANNOTATION_COLOR);
            }
            return;
        }

        if (drawing.points.size() < 2) return;
        const SDL_FPoint a = worldToScreen(drawing.points[0]);
        const SDL_FPoint b = worldToScreen(drawing.points[1]);

        const float dx = b.x - a.x;
        const float dy = b.y - a.y;
        const float len = std::sqrt(dx * dx + dy * dy);

        // Inline pixel measurement at the midpoint, fixed screen size.
        const float worldDx = drawing.points[1].x - drawing.points[0].x;
        const float worldDy = drawing.points[1].y - drawing.points[0].y;
        const long pixels = std::lround(std::sqrt(worldDx * worldDx + worldDy * worldDy));
        const std::string label = std::format("{}px", pixels);

        const float textScale = 2.0f;
        const float gap = 6.0f;
        const float textW =
            static_cast<float>(stb_easy_font_width(const_cast<char*>(label.c_str()))) * textScale;
        const float glyphHeight = 8.0f * textScale;
        const float lineHeight =
            static_cast<float>(stb_easy_font_height(const_cast<char*>(label.c_str()))) * textScale;

        const float midX = (a.x + b.x) * 0.5f;
        const float midY = (a.y + b.y) * 0.5f;
        const float textX = std::clamp(midX - textW * 0.5f, 0.0f,
                                       std::max(0.0f, viewW - textW));
        const float textY = std::clamp(midY - glyphHeight * 0.5f, 0.0f,
                                       std::max(0.0f, viewH - lineHeight));

        if (len > 0.0001f) {
            const float ux = dx / len;
            const float uy = dy / len;

            // Endpoint ticks, perpendicular to the line.
            const float nx = -uy * 6.0f;
            const float ny = ux * 6.0f;
            drawThickLine(renderer, a.x - nx, a.y - ny, a.x + nx, a.y + ny,
                          1.5f, ANNOTATION_COLOR);
            drawThickLine(renderer, b.x - nx, b.y - ny, b.x + nx, b.y + ny,
                          1.5f, ANNOTATION_COLOR);

            // Split line around label: ---- 50px ----
            const float gapHalf = textW * 0.5f + gap;
            const float tMid = ((textX + textW * 0.5f) - a.x) * ux +
                               ((textY + glyphHeight * 0.5f) - a.y) * uy;
            const float t0 = std::clamp(tMid - gapHalf, 0.0f, len);
            const float t1 = std::clamp(tMid + gapHalf, 0.0f, len);

            if (t0 > 0.5f) {
                drawThickLine(renderer, a.x, a.y, a.x + ux * t0, a.y + uy * t0,
                              ANNOTATION_THICKNESS, ANNOTATION_COLOR);
            }
            if (t1 < len - 0.5f) {
                drawThickLine(renderer, a.x + ux * t1, a.y + uy * t1, b.x, b.y,
                              ANNOTATION_THICKNESS, ANNOTATION_COLOR);
            }
        } else {
            drawThickLine(renderer, a.x, a.y, b.x, b.y, ANNOTATION_THICKNESS, ANNOTATION_COLOR);
        }

        drawTextScaled(renderer, textX, textY, label.c_str(), LABEL_TEXT_COLOR, textScale);
    };

    Uint64 lastTime = SDL_GetPerformanceCounter();
    const Uint64 perfFreq = SDL_GetPerformanceFrequency();

    bool running = true;
    SDL_Event e;

    auto processEvent = [&](const SDL_Event& ev) {
        if (ev.type == SDL_QUIT) {
            running = false;
        } else if (ev.type == SDL_KEYDOWN) {
            if (ev.key.keysym.sym == SDLK_ESCAPE) {
                if (ocrMode) {
                    cancelOcr();
                } else if (!ocrOverlay.empty()) {
                    clearOcrOverlay();
                    statusText.clear();
                    statusUntil = 0;
                    if (arrowCursor) {
                        SDL_SetCursor(arrowCursor);
                    }
                } else {
                    running = false;
                }
            } else if (ocrMode) {
                if (ev.key.keysym.sym == SDLK_o && ev.key.repeat == 0) {
                    cancelOcr();
                }
            } else if (ev.key.keysym.sym == SDLK_q) {
                running = false;
            } else if (ev.key.keysym.sym == SDLK_o && ev.key.repeat == 0) {
                if (!pollOcrLoad()) {
                    if (!ocrLoadDone) {
                        pendingOcrStart = true;
                        setStatus("Loading OCR...", 5000);
                    } else {
                        setStatus("OCR unavailable");
                    }
                } else if (!isDrawing && !isDragging) {
                    beginOcrSelection();
                }
            } else if (ev.key.keysym.sym == SDLK_c &&
                       (SDL_GetModState() & KMOD_CTRL) != 0) {
                if (ocrHasSelection) {
                    copyOcrSelection();
                }
            } else if (ev.key.keysym.sym == SDLK_r || ev.key.keysym.sym == SDLK_0 ||
                       ev.key.keysym.sym == SDLK_BACKSPACE) {
                targetZoom = 1.0f;
                targetOffX = homeOffX;
                targetOffY = homeOffY;
                spotlightOn = false;
            } else if (ev.key.keysym.sym == SDLK_l) {
                spotlightOn = !spotlightOn;
            } else if (ev.key.keysym.sym == SDLK_SPACE && ev.key.repeat == 0) {
                const Uint64 nowTicks = SDL_GetTicks64();
                if (lastSpacePress != 0 && nowTicks - lastSpacePress <= DOUBLE_TAP_MS) {
                    targetZoom = 1.0f;
                    targetOffX = homeOffX;
                    targetOffY = homeOffY;
                    spotlightOn = false;
                    lastSpacePress = 0;
                } else {
                    lastSpacePress = nowTicks;
                }
            } else if (ev.key.keysym.sym == SDLK_x) {
                drawings.clear();
                activeDrawing.points.clear();
                isDrawing = false;
            } else if (ev.key.keysym.sym == SDLK_z &&
                       (SDL_GetModState() & KMOD_CTRL) != 0) {
                if (!drawings.empty()) {
                    drawings.pop_back();
                }
            } else if (ev.key.keysym.sym == SDLK_LEFTBRACKET) {
                spotlightRadius = std::max(60.0f, spotlightRadius - 20.0f);
            } else if (ev.key.keysym.sym == SDLK_RIGHTBRACKET) {
                spotlightRadius = std::min(viewH * 0.7f, spotlightRadius + 20.0f);
            }
        } else if (ev.type == SDL_MOUSEWHEEL) {
            if (ocrMode || ocrTextSelecting) {
                return;
            }
            float wheelDelta = (ev.wheel.preciseY != 0.0f) ? ev.wheel.preciseY
                                                           : static_cast<float>(ev.wheel.y);
            if (ev.wheel.direction == SDL_MOUSEWHEEL_FLIPPED) {
                wheelDelta = -wheelDelta;
            }

            if (wheelDelta != 0.0f) {
                updateLiveCursor();

                // Ctrl + wheel resizes the spotlight instead of zooming
                if ((SDL_GetModState() & KMOD_CTRL) != 0) {
                    spotlightRadius = std::clamp(
                        spotlightRadius + wheelDelta * 40.0f,
                        60.0f,
                        viewH * 0.7f
                    );
                    if (!forceSpotlightOff) {
                        spotlightOn = true;
                    }
                    return;
                }

                float u = (cursorLogicalX - currentOffX) / currentZoom;
                float v = (cursorLogicalY - currentOffY) / currentZoom;

                float zoomFactor = std::pow(1.20f, wheelDelta);
                float newTargetZoom = std::clamp(targetZoom * zoomFactor, fitZoom, 32.0f);

                if (newTargetZoom <= fitZoom + 0.0001f) {
                    // Fully zoomed out: show the whole canvas, centered.
                    targetZoom = fitZoom;
                    targetOffX = (viewW - canvasW * targetZoom) * 0.5f;
                    targetOffY = (viewH - canvasH * targetZoom) * 0.5f;
                    spotlightOn = false;
                } else {
                    targetZoom = newTargetZoom;
                    targetOffX = clampOffX(cursorLogicalX - targetZoom * u, targetZoom);
                    targetOffY = clampOffY(cursorLogicalY - targetZoom * v, targetZoom);

                    if(!forceSpotlightOff) {
                        spotlightOn = true;
                    } else {
                        spotlightOn = false;
                    }
                }
            }
        } else if (ev.type == SDL_MOUSEBUTTONDOWN) {
            if (ocrMode) {
                if (ev.button.button == SDL_BUTTON_LEFT && !ocrSelecting) {
                    updateLiveCursor();
                    const SDL_FPoint p =
                        clampToCanvas(screenToWorld(cursorLogicalX, cursorLogicalY));
                    ocrStart = p;
                    ocrEnd = p;
                    ocrSelecting = true;
                }
                return;
            }
            if (ev.button.button == SDL_BUTTON_MIDDLE) {
                forceSpotlightOff = !forceSpotlightOff;
                if (!forceSpotlightOff) {
                    spotlightOn = true;
                } else {
                    spotlightOn = false;
                }
            } else if (ev.button.button == SDL_BUTTON_LEFT) {
                if (!isDrawing) {
                    updateLiveCursor();
                    const SDL_FPoint screenPoint{ cursorLogicalX, cursorLogicalY };
                    int hitLine = -1;
                    int hitChar = 0;
                    if (!ocrOverlay.empty() &&
                        findOcrLine(screenPoint, hitLine, hitChar, false)) {
                        ocrHasSelection = true;
                        ocrTextSelecting = true;
                        ocrSelectionDragged = false;
                        ocrSelAnchorLine = hitLine;
                        ocrSelAnchorChar = hitChar;
                        ocrSelCurrentLine = hitLine;
                        ocrSelCurrentChar = hitChar;
                        ocrHoverLine = hitLine;
                        if (ibeamCursor) {
                            SDL_SetCursor(ibeamCursor);
                        }
                    } else {
                        if (!ocrOverlay.empty()) {
                            clearOcrSelection();
                        }
                        // Left mouse button drags around the canvas, including between screens
                        isDragging = true;
                    }
                }
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                if (!isDragging) {
                    updateLiveCursor();
                    activeDrawing.tool = (SDL_GetModState() & KMOD_SHIFT) != 0
                        ? DrawTool::Measure
                        : DrawTool::Pen;
                    activeDrawing.points.clear();
                    const SDL_FPoint p = screenToWorld(cursorLogicalX, cursorLogicalY);
                    activeDrawing.points.push_back(p);
                    if (activeDrawing.tool == DrawTool::Measure) {
                        activeDrawing.points.push_back(p);
                    }
                    isDrawing = true;
                    if (crosshairCursor) {
                        SDL_SetCursor(crosshairCursor);
                    }
                }
            }
        } else if (ev.type == SDL_MOUSEBUTTONUP) {
            if (ocrMode) {
                if (ev.button.button == SDL_BUTTON_LEFT && ocrSelecting) {
                    updateLiveCursor();
                    ocrEnd = clampToCanvas(screenToWorld(cursorLogicalX, cursorLogicalY));
                    ocrSelecting = false;
                    ocrMode = false;
                    if (arrowCursor) {
                        SDL_SetCursor(arrowCursor);
                    }
                    runOcrSelection();
                }
                return;
            }
            if (ev.button.button == SDL_BUTTON_LEFT && ocrTextSelecting) {
                ocrTextSelecting = false;
                if (!ocrSelectionDragged &&
                    ocrSelAnchorLine >= 0 &&
                    ocrSelAnchorLine < static_cast<int>(ocrOverlay.size())) {
                    const int count = static_cast<int>(
                        ocrOverlay[ocrSelAnchorLine].chars.size());
                    if (count > 0) {
                        ocrSelAnchorChar = 0;
                        ocrSelCurrentLine = ocrSelAnchorLine;
                        ocrSelCurrentChar = count - 1;
                    }
                }
                copyOcrSelection();
                if (arrowCursor) {
                    SDL_SetCursor(arrowCursor);
                }
                return;
            }
            if (ev.button.button == SDL_BUTTON_LEFT) {
                isDragging = false;
            } else if (ev.button.button == SDL_BUTTON_RIGHT) {
                if (isDrawing) {
                    finishStroke();
                    isDrawing = false;
                }
                if (arrowCursor) {
                    SDL_SetCursor(arrowCursor);
                }
            } else if (ev.button.button == SDL_BUTTON_MIDDLE) {
                isDragging = false;
            }
        } else if (ev.type == SDL_MOUSEMOTION) {
            updateLiveCursor();
            if (ocrMode) {
                if (ocrSelecting) {
                    ocrEnd = clampToCanvas(screenToWorld(cursorLogicalX, cursorLogicalY));
                }
                return;
            }
            if (ocrTextSelecting) {
                const SDL_FPoint screenPoint{ cursorLogicalX, cursorLogicalY };
                int hitLine = -1;
                int hitChar = 0;
                if (findOcrLine(screenPoint, hitLine, hitChar, true)) {
                    if (hitLine != ocrSelCurrentLine ||
                        hitChar != ocrSelCurrentChar) {
                        ocrSelCurrentLine = hitLine;
                        ocrSelCurrentChar = hitChar;
                        ocrSelectionDragged = true;
                    }
                }
                return;
            }
            if (isDrawing) {
                const SDL_FPoint p = screenToWorld(cursorLogicalX, cursorLogicalY);
                if (activeDrawing.tool == DrawTool::Measure) {
                    if (activeDrawing.points.size() >= 2) {
                        activeDrawing.points[1] = p;
                    }
                } else if (!activeDrawing.points.empty()) {
                    const SDL_FPoint& last = activeDrawing.points.back();
                    if (std::hypot(p.x - last.x, p.y - last.y) * currentZoom >= 1.5f) {
                        activeDrawing.points.push_back(p);
                    }
                }
            } else if (isDragging) {
                targetOffX = clampOffX(targetOffX + static_cast<float>(ev.motion.xrel), targetZoom);
                targetOffY = clampOffY(targetOffY + static_cast<float>(ev.motion.yrel), targetZoom);

                currentOffX = targetOffX;
                currentOffY = targetOffY;
            } else if (!ocrOverlay.empty()) {
                const SDL_FPoint screenPoint{ cursorLogicalX, cursorLogicalY };
                int hitLine = -1;
                int hitChar = 0;
                ocrHoverLine = findOcrLine(screenPoint, hitLine, hitChar, false)
                    ? hitLine : -1;
                if (ocrHoverLine >= 0) {
                    if (ibeamCursor) SDL_SetCursor(ibeamCursor);
                } else if (arrowCursor) {
                    SDL_SetCursor(arrowCursor);
                }
            }
        }
    };

    while (running) {
        if (quitRequested) {
            running = false;
            break;
        }

        while (SDL_PollEvent(&e)) {
            processEvent(e);
        }

        if (!ocrLoadDone) {
            pollOcrLoad();
        }
        if (pendingOcrStart && ocrLoadDone) {
            pendingOcrStart = false;
            if (ocrPipeline && !isDrawing && !isDragging) {
                beginOcrSelection();
            } else if (!ocrPipeline) {
                setStatus("OCR unavailable");
            }
        }

        // Rigid tracking: fetch instantaneous hardware pointer coordinates
        updateLiveCursor();

        Uint64 now = SDL_GetPerformanceCounter();
        float dt = static_cast<float>(now - lastTime) / static_cast<float>(perfFreq);
        lastTime = now;
        if (dt > 0.05f) dt = 0.05f;

        bool isZoomAnimating = (std::abs(currentZoom - targetZoom) > 0.0001f ||
                                std::abs(currentOffX - targetOffX) > 0.01f ||
                                std::abs(currentOffY - targetOffY) > 0.01f ||
                                isDragging || isDrawing);

        if (isZoomAnimating) {
            float factor = 1.0f - std::exp(-18.0f * dt);
            currentZoom += (targetZoom - currentZoom) * factor;
            currentOffX += (targetOffX - currentOffX) * factor;
            currentOffY += (targetOffY - currentOffY) * factor;

            if (currentZoom <= fitZoom + 0.0001f) {
                currentZoom = fitZoom;
                currentOffX = (viewW - canvasW * currentZoom) * 0.5f;
                currentOffY = (viewH - canvasH * currentZoom) * 0.5f;
            } else {
                currentOffX = clampOffX(currentOffX, currentZoom);
                currentOffY = clampOffY(currentOffY, currentZoom);
            }

            if (std::abs(currentZoom - targetZoom) < 0.0005f &&
                std::abs(currentOffX - targetOffX) < 0.05f &&
                std::abs(currentOffY - targetOffY) < 0.05f) {
                currentZoom = targetZoom;
                currentOffX = targetOffX;
                currentOffY = targetOffY;
            }
        }

        const bool spotlightActive = spotlightOn;

        // The border leaves the draw color yellow, and SDL_RenderClear uses it.
        SDL_SetRenderDrawColor(renderer, 0, 0, 0, 0xFF);
        SDL_RenderClear(renderer);

        // 1. Render the canvas: every monitor at its real position, black gaps included
        SDL_FRect dstRect = {
            currentOffX,
            currentOffY,
            canvasW * currentZoom,
            canvasH * currentZoom
        };
        SDL_RenderCopyF(renderer, texture, nullptr, &dstRect);

        // 2. Render lightbulb spotlight with immediate cutoff and zero lag
        if (spotlightActive) {
            // Re-query pointer right before drawing spotlight to guarantee zero latency
            updateLiveCursor();

            const float R = spotlightRadius;
            const float x0 = cursorLogicalX - R;
            const float y0 = cursorLogicalY - R;
            const float x1 = cursorLogicalX + R;
            const float y1 = cursorLogicalY + R;
            const float W = viewW;
            const float H = viewH;

            const Uint8 alphaByte = static_cast<Uint8>(MAX_DIM_ALPHA * 255.0f);

            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, alphaByte);

            // Top rect
            if (y0 > 0.0f) {
                SDL_FRect topRect = { 0.0f, 0.0f, W, y0 };
                SDL_RenderFillRectF(renderer, &topRect);
            }
            // Bottom rect
            if (y1 < H) {
                SDL_FRect bottomRect = { 0.0f, y1, W, H - y1 };
                SDL_RenderFillRectF(renderer, &bottomRect);
            }

            // Vertical band around the spotlight
            float spanTop = std::max(0.0f, y0);
            float spanBottom = std::min(H, y1);
            float spanHeight = spanBottom - spanTop;

            if (spanHeight > 0.0f) {
                if (x0 > 0.0f) {
                    SDL_FRect leftRect = { 0.0f, spanTop, x0, spanHeight };
                    SDL_RenderFillRectF(renderer, &leftRect);
                }
                if (x1 < W) {
                    SDL_FRect rightRect = { x1, spanTop, W - x1, spanHeight };
                    SDL_RenderFillRectF(renderer, &rightRect);
                }
            }

            // Dim mask: clear light circle inside, sharp cutoff to dimmed outside
            SDL_SetTextureAlphaMod(dimMaskTexture, alphaByte);
            SDL_FRect spotRect = { x0, y0, 2.0f * R, 2.0f * R };
            SDL_RenderCopyF(renderer, dimMaskTexture, nullptr, &spotRect);
        }

        // 3. Annotations, drawn above the screenshot and spotlight so they stay visible
        for (const Drawing& drawing : drawings) {
            drawDrawing(drawing);
        }
        if (isDrawing) {
            drawDrawing(activeDrawing);
        }

        // 4. OCR text overlay, above annotations. Recognized lines are shown on
        //    top of the screenshot and characters can be selected with the mouse.
        if (!ocrOverlay.empty()) {
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            for (int li = 0; li < static_cast<int>(ocrOverlay.size()); ++li) {
                const OcrOverlayLine& line = ocrOverlay[li];
                const OcrTextLayout layout = computeOcrTextLayout(line);
                SDL_FPoint screenQuad[4];
                for (int k = 0; k < 4; ++k) {
                    screenQuad[k] = worldToScreen(line.quad[k]);
                }

                // Solid black backing behind the recognized overlay text.
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
                SDL_RenderFillRectF(renderer, &layout.boxRect);

                // Highlight selected characters using the same layout that is
                // used for text drawing and mouse hit testing.
                const int charCount = static_cast<int>(line.chars.size());
                if (ocrHasSelection && charCount > 0 &&
                    static_cast<int>(line.charBounds.size()) == charCount + 1) {
                    const SDL_Color selectColor{ 0x33, 0x99, 0xFF, 150 };
                    for (int ci = 0; ci < charCount; ++ci) {
                        if (!isOcrCharSelected(li, ci)) continue;
                        const float x0 = layout.textRect.x +
                            line.charBounds[ci] * layout.textRect.w;
                        const float x1 = layout.textRect.x +
                            line.charBounds[ci + 1] * layout.textRect.w;
                        const SDL_FRect cell{
                            x0, layout.textRect.y,
                            std::max(1.0f, x1 - x0), layout.textRect.h
                        };
                        SDL_SetRenderDrawColor(
                            renderer, selectColor.r, selectColor.g,
                            selectColor.b, selectColor.a);
                        SDL_RenderFillRectF(renderer, &cell);
                    }
                }

                // Render the recognized text on top of the region.
                if (!line.display.empty() && layout.textRect.w > 0.0f &&
                    layout.textRect.h > 0.0f) {
                    drawTextScaled(renderer, layout.textRect.x,
                                   layout.textRect.y, line.display.c_str(),
                                   { 240, 250, 255, 255 }, layout.scale);
                }

                const SDL_Color borderColor = (li == ocrHoverLine)
                    ? SDL_Color{ 255, 255, 255, 230 }
                    : SDL_Color{ 0x33, 0xCC, 0xFF, 220 };
                for (int k = 0; k < 4; ++k) {
                    const SDL_FPoint a = screenQuad[k];
                    const SDL_FPoint b = screenQuad[(k + 1) % 4];
                    drawThickLine(renderer, a.x, a.y, b.x, b.y, 1.5f, borderColor);
                }
            }
        }

        // 5. OCR rectangle selection overlay, above annotations
        if (ocrMode && ocrSelecting) {
            const float minX = std::min(ocrStart.x, ocrEnd.x);
            const float maxX = std::max(ocrStart.x, ocrEnd.x);
            const float minY = std::min(ocrStart.y, ocrEnd.y);
            const float maxY = std::max(ocrStart.y, ocrEnd.y);
            const SDL_FPoint a = worldToScreen({ minX, minY });
            const SDL_FPoint b = worldToScreen({ maxX, maxY });
            const SDL_FRect sel = { a.x, a.y, b.x - a.x, b.y - a.y };

            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0x33, 0xCC, 0xFF, 48);
            SDL_RenderFillRectF(renderer, &sel);

            if (sel.w >= 1.0f && sel.h >= 1.0f) {
                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
                SDL_SetRenderDrawColor(renderer, 0x33, 0xCC, 0xFF, 0xFF);
                const float T = 2.0f;
                const SDL_FRect selBorder[4] = {
                    { sel.x, sel.y, sel.w, T },
                    { sel.x, sel.y + sel.h - T, sel.w, T },
                    { sel.x, sel.y, T, sel.h },
                    { sel.x + sel.w - T, sel.y, T, sel.h },
                };
                SDL_RenderFillRectsF(renderer, selBorder, 4);

                const std::string sizeLabel = std::format(
                    "{} x {}", std::lround(maxX - minX), std::lround(maxY - minY)
                );
                const float textScale = 2.0f;
                const float textW = static_cast<float>(
                    stb_easy_font_width(const_cast<char*>(sizeLabel.c_str()))) * textScale;
                const float lineHeight = static_cast<float>(
                    stb_easy_font_height(const_cast<char*>(sizeLabel.c_str()))) * textScale;
                const float textX = std::clamp(
                    sel.x, 0.0f, std::max(0.0f, viewW - textW));
                float textY = sel.y - lineHeight - 6.0f;
                if (textY < 0.0f) {
                    textY = std::min(sel.y + 6.0f,
                                     std::max(0.0f, viewH - lineHeight));
                }

                SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
                SDL_SetRenderDrawColor(renderer, 0, 0, 0, 170);
                const SDL_FRect labelBg = {
                    textX - 4.0f, textY - 2.0f, textW + 8.0f, lineHeight + 4.0f
                };
                SDL_RenderFillRectF(renderer, &labelBg);
                drawTextScaled(renderer, textX, textY, sizeLabel.c_str(),
                               { 255, 255, 255, 255 }, textScale);
            }
        }

        // 6. Frame: yellow normally, green while drawing, cyan during OCR selection
        const float BORDER_THICKNESS = 3.0f;
        const float borderW = viewW;
        const float borderH = viewH;
        Uint8 borderR = 0xFF;
        Uint8 borderG = 0xDD;
        Uint8 borderB = 0x33;
        if (ocrMode) {
            borderR = 0x33;
            borderG = 0xCC;
            borderB = 0xFF;
        } else if (isDrawing) {
            borderR = 0x33;
            borderG = 0xFF;
            borderB = 0x66;
        }
        SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_NONE);
        SDL_SetRenderDrawColor(renderer, borderR, borderG, borderB, 0xFF);
        const SDL_FRect borderRects[4] = {
            { 0.0f, 0.0f, borderW, BORDER_THICKNESS },
            { 0.0f, borderH - BORDER_THICKNESS, borderW, BORDER_THICKNESS },
            { 0.0f, 0.0f, BORDER_THICKNESS, borderH },
            { borderW - BORDER_THICKNESS, 0.0f, BORDER_THICKNESS, borderH },
        };
        SDL_RenderFillRectsF(renderer, borderRects, 4);

        // 7. Status message after OCR
        if (!statusText.empty() && SDL_GetTicks64() < statusUntil) {
            const float textScale = 2.0f;
            const float textW = static_cast<float>(
                stb_easy_font_width(const_cast<char*>(statusText.c_str()))) * textScale;
            const float lineHeight = static_cast<float>(
                stb_easy_font_height(const_cast<char*>(statusText.c_str()))) * textScale;
            const float textX = std::max(0.0f, (viewW - textW) * 0.5f);
            const float textY = std::max(0.0f, viewH - lineHeight - 28.0f);
            SDL_SetRenderDrawBlendMode(renderer, SDL_BLENDMODE_BLEND);
            SDL_SetRenderDrawColor(renderer, 0, 0, 0, 180);
            const SDL_FRect bg = {
                textX - 8.0f, textY - 4.0f, textW + 16.0f, lineHeight + 8.0f
            };
            SDL_RenderFillRectF(renderer, &bg);
            drawTextScaled(renderer, textX, textY, statusText.c_str(),
                           { 255, 255, 255, 255 }, textScale);
        }

        SDL_RenderPresent(renderer);

        // Frame pacing: sleep when idle to save CPU, run fast when active/animating
        if (!spotlightActive && !isZoomAnimating) {
            SDL_Delay(10);
        } else {
            SDL_Delay(1);
        }
    }

    if (xDisplay) {
        XCloseDisplay(xDisplay);
    }
    if (arrowCursor) SDL_FreeCursor(arrowCursor);
    if (crosshairCursor) SDL_FreeCursor(crosshairCursor);
    if (ibeamCursor) SDL_FreeCursor(ibeamCursor);
    SDL_DestroyTexture(dimMaskTexture);
    SDL_DestroyTexture(texture);
    SDL_DestroyRenderer(renderer);
    SDL_DestroyWindow(window);
    SDL_Quit();
    stbi_image_free(pixels);
    return 0;
}
