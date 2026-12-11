/*
 * SAGE demo harness: raygui standalone backend over sage_ui immediate draws.
 *
 * raygui.h (vendor/raylib, unmodified) declares the functions below as static
 * and expects them in the translation unit that holds its implementation.
 */
#include <stdlib.h>
#include <string.h>

#include "sage_demo_gui.h" /* raygui declarations + standalone types */

#define DEMO_GUI_FONT_BASE 14 /* sage_ui glyph cell height at scale 1 */
#define DEMO_GUI_GLYPHS 224   /* codepoints 32..255, raylib default-font layout */

static SageUiContext* g_ui = NULL;
static const SageInput* g_in = NULL;
static int32_t g_view_w = 1280, g_view_h = 720;

/* raygui 5.1-dev's implementation also calls these raylib functions in
 * standalone mode without listing them as requirements; define them before
 * the implementation is compiled. */
static int GetCodepoint(const char* text, int* codepointSize) {
    const unsigned char* t = (const unsigned char*)text;
    int size = 1, cp = 0x3f;
    if (!t || !t[0]) { if (codepointSize) *codepointSize = 1; return 0x3f; }
    if (t[0] < 0x80) { cp = t[0]; }
    else if ((t[0] & 0xE0) == 0xC0 && (t[1] & 0xC0) == 0x80) { cp = ((t[0] & 0x1F) << 6) | (t[1] & 0x3F); size = 2; }
    else if ((t[0] & 0xF0) == 0xE0 && (t[1] & 0xC0) == 0x80 && (t[2] & 0xC0) == 0x80) {
        cp = ((t[0] & 0x0F) << 12) | ((t[1] & 0x3F) << 6) | (t[2] & 0x3F); size = 3;
    } else if ((t[0] & 0xF8) == 0xF0 && (t[1] & 0xC0) == 0x80 && (t[2] & 0xC0) == 0x80 && (t[3] & 0xC0) == 0x80) {
        cp = ((t[0] & 0x07) << 18) | ((t[1] & 0x3F) << 12) | ((t[2] & 0x3F) << 6) | (t[3] & 0x3F); size = 4;
    }
    if (codepointSize) *codepointSize = size;
    return cp;
}
static int GetCodepointPrevious(const char* text, int* codepointSize) {
    const char* p = text;
    int cp = 0x3f, size = 0;
    if (codepointSize) *codepointSize = 0;
    if (!text) return cp;
    do { --p; } while (((unsigned char)*p & 0xC0) == 0x80 && (text - p) < 4);
    cp = GetCodepoint(p, &size);
    if (codepointSize) *codepointSize = (int)(text - p);
    return cp;
}
static int GetGlyphIndex(Font font, int codepoint) {
    int i = codepoint - 32;
    if (i < 0 || i >= font.glyphCount) i = '?' - 32;
    return (i >= 0 && i < font.glyphCount) ? i : 0;
}
static int GetScreenWidth(void) { return (int)g_view_w; }
static int GetScreenHeight(void) { return (int)g_view_h; }
static const char* GetClipboardText(void) { return NULL; }
static void UnloadTexture(Texture2D texture) { (void)texture; }
/* Icons baked into a font atlas need a texture; sage_ui has none, so raygui
 * falls back to drawing icons rectangle-by-rectangle (guiIconFontOffsetY == 0). */
static void DrawTexturePro(Texture2D texture, Rectangle source, Rectangle dest, Vector2 origin, float rotation, Color tint) {
    (void)texture; (void)source; (void)dest; (void)origin; (void)rotation; (void)tint;
}
#ifndef RL_CALLOC
#define RL_CALLOC(n, sz) calloc(n, sz)
#endif
#ifndef RL_FREE
#define RL_FREE(p) free(p)
#endif

/* Standalone raygui maps every input macro to 0; route them to the backend
 * functions below instead (raygui is compiled as-is, only configured). */
#undef GUI_BUTTON_DOWN
#undef GUI_BUTTON_DOWN_ALT
#undef GUI_BUTTON_PRESSED
#undef GUI_BUTTON_PRESSED_MID
#undef GUI_BUTTON_RELEASED
#undef GUI_SCROLL_DELTA
#undef GUI_POINTER_POSITION
#undef GUI_KEY_DOWN
#undef GUI_KEY_PRESSED
#undef GUI_INPUT_KEY
#define GUI_BUTTON_DOWN IsMouseButtonDown(0)
#define GUI_BUTTON_DOWN_ALT IsMouseButtonDown(1)
#define GUI_BUTTON_PRESSED IsMouseButtonPressed(0)
#define GUI_BUTTON_PRESSED_MID IsMouseButtonPressed(2)
#define GUI_BUTTON_RELEASED IsMouseButtonReleased(0)
#define GUI_SCROLL_DELTA GetMouseWheelMove()
#define GUI_POINTER_POSITION GetMousePosition()
#define GUI_KEY_DOWN(key) IsKeyDown(key)
#define GUI_KEY_PRESSED(key) IsKeyPressed(key)
#define GUI_INPUT_KEY GetCharPressed()
/* raylib key codes raygui uses beyond the six its standalone block defines. */
#define KEY_V 86
#define KEY_MINUS 45
#define KEY_DELETE 261
#define KEY_HOME 268
#define KEY_END 269
#define KEY_KP_ENTER 335
#define KEY_LEFT_SHIFT 340
#define KEY_LEFT_CONTROL 341
#define KEY_RIGHT_CONTROL 345

/* raygui's own code is compiled as-is; silence only its unused-parameter /
 * unused-helper noise. */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wunused-parameter"
#pragma GCC diagnostic ignored "-Wunused-function"
#endif
#define RAYGUI_IMPLEMENTATION
#include "raygui.h"
#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif
static int g_captured_now = 0;
static int g_captured_prev = 0;
static int g_styled = 0;

static void color_to_rgba(Color c, float out[4]) {
    out[0] = (float)c.r / 255.0f;
    out[1] = (float)c.g / 255.0f;
    out[2] = (float)c.b / 255.0f;
    out[3] = (float)c.a / 255.0f;
}

static void note_pointer(float x, float y, float w, float h) {
    if (!g_in) return;
    if (g_in->mouse_x >= x && g_in->mouse_x < x + w && g_in->mouse_y >= y && g_in->mouse_y < y + h) {
        g_captured_now = 1;
    }
}

/* ---- input --------------------------------------------------------------- */
static Vector2 GetMousePosition(void) {
    Vector2 p = { -10000.0f, -10000.0f };
    if (g_in) { p.x = g_in->mouse_x; p.y = g_in->mouse_y; }
    return p;
}
static float GetMouseWheelMove(void) { return g_in ? g_in->mouse_wheel : 0.0f; }

static int map_mouse(int button) {
    switch (button) {
    case 0: return SAGE_MOUSE_LEFT;
    case 1: return SAGE_MOUSE_RIGHT;
    case 2: return SAGE_MOUSE_MIDDLE;
    default: return -1;
    }
}
static bool IsMouseButtonDown(int button) {
    int b = map_mouse(button);
    return g_in && b >= 0 && g_in->mouse_down[b];
}
static bool IsMouseButtonPressed(int button) {
    int b = map_mouse(button);
    return g_in && b >= 0 && g_in->mouse_pressed[b];
}
static bool IsMouseButtonReleased(int button) {
    int b = map_mouse(button);
    return g_in && b >= 0 && g_in->mouse_released[b];
}

static SageKey map_key(int key) {
    switch (key) {
    case KEY_RIGHT: return SAGE_KEY_RIGHT;
    case KEY_LEFT: return SAGE_KEY_LEFT;
    case KEY_DOWN: return SAGE_KEY_DOWN;
    case KEY_UP: return SAGE_KEY_UP;
    case KEY_BACKSPACE: return SAGE_KEY_BACKSPACE;
    case KEY_ENTER: return SAGE_KEY_RETURN;
    case KEY_KP_ENTER: return SAGE_KEY_RETURN;
    case KEY_LEFT_SHIFT: return SAGE_KEY_LSHIFT;
    case KEY_LEFT_CONTROL: return SAGE_KEY_LCTRL;
    case KEY_RIGHT_CONTROL: return SAGE_KEY_RCTRL;
    default: break;
    }
    if (key >= 'A' && key <= 'Z') return (SageKey)(SAGE_KEY_A + (key - 'A'));
    if (key >= '0' && key <= '9') return (SageKey)(SAGE_KEY_0 + (key - '0'));
    return SAGE_KEY_UNKNOWN;
}
static bool IsKeyDown(int key) {
    SageKey k = map_key(key);
    return g_in && k != SAGE_KEY_UNKNOWN && sage_input_key_down(g_in, k);
}
static bool IsKeyPressed(int key) {
    SageKey k = map_key(key);
    return g_in && k != SAGE_KEY_UNKNOWN && sage_input_key_pressed(g_in, k);
}
/* SageInput carries no text events yet; text-entry widgets stay read-only. */
static int GetCharPressed(void) { return 0; }

/* ---- drawing ------------------------------------------------------------- */
static void DrawRectangle(int x, int y, int width, int height, Color color) {
    if (!g_ui || color.a == 0 || width <= 0 || height <= 0) return;
    SageUiRect r = { (float)x, (float)y, (float)width, (float)height };
    float rgba[4];
    color_to_rgba(color, rgba);
    sage_ui_draw_rect(g_ui, r, rgba);
    note_pointer(r.x, r.y, r.w, r.h);
}

/* raylib order is counter-clockwise from the top-left: TL, BL, BR, TR. */
static void DrawRectangleGradientEx(Rectangle rec, Color col1, Color col2, Color col3, Color col4) {
    if (!g_ui) return;
    SageUiRect r = { rec.x, rec.y, rec.width, rec.height };
    float tl[4], bl[4], br[4], tr[4];
    color_to_rgba(col1, tl);
    color_to_rgba(col2, bl);
    color_to_rgba(col3, br);
    color_to_rgba(col4, tr);
    sage_ui_draw_rect_gradient(g_ui, r, tl, tr, br, bl);
    note_pointer(r.x, r.y, r.w, r.h);
}

/* ---- text: a raygui Font describing sage_ui's SDF glyph grid --------------- */
/* One static font for the process: raygui compares texture ids to decide
 * whether to (re)install the default font, and skips text when the id is 0,
 * so it carries a pseudo id of 1. Static storage, never freed by raygui. */
static Rectangle g_font_recs[DEMO_GUI_GLYPHS];
static GlyphInfo g_font_glyphs[DEMO_GUI_GLYPHS];

static Font GetFontDefault(void) {
    Font f;
    memset(&f, 0, sizeof(f));
    if (g_font_glyphs[0].value == 0) {
        for (int i = 0; i < DEMO_GUI_GLYPHS; ++i) {
            g_font_recs[i].width = 12.0f;
            g_font_recs[i].height = (float)DEMO_GUI_FONT_BASE;
            g_font_glyphs[i].value = 32 + i;
            g_font_glyphs[i].advanceX = 10;
        }
    }
    f.baseSize = DEMO_GUI_FONT_BASE;
    f.glyphCount = DEMO_GUI_GLYPHS;
    f.recs = g_font_recs;
    f.glyphs = g_font_glyphs;
    f.texture.id = 1u;
    f.texture.width = 256;
    f.texture.height = 128;
    return f;
}

static Font LoadFontEx(const char* fileName, int fontSize, int* codepoints, int codepointCount) {
    (void)fileName; (void)fontSize; (void)codepoints; (void)codepointCount;
    return GetFontDefault(); /* .rgs fonts are not loaded: always the SDF font */
}
static void SetShapesTexture(Texture2D tex, Rectangle rec) { (void)tex; (void)rec; }
static char* LoadFileText(const char* fileName) { (void)fileName; return NULL; }
static void UnloadFileText(char* text) { (void)text; }
static const char* GetDirectoryPath(const char* filePath) { (void)filePath; return ""; }
static int* LoadCodepoints(const char* text, int* count) {
    (void)text;
    if (count) *count = 0;
    return NULL;
}
static void UnloadCodepoints(int* codepoints) { (void)codepoints; }
static unsigned char* DecompressData(const unsigned char* compData, int compDataSize, int* dataSize) {
    (void)compData; (void)compDataSize;
    if (dataSize) *dataSize = 0;
    return NULL;
}

static void DrawTextCodepoint(Font font, int codepoint, Vector2 position, float fontSize, Color tint) {
    (void)font;
    if (!g_ui || codepoint <= 32 || codepoint >= 127 || tint.a == 0) return;
    char s[2] = { (char)codepoint, 0 };
    float rgba[4];
    color_to_rgba(tint, rgba);
    sage_ui_draw_text(g_ui, position.x, position.y, fontSize / (float)DEMO_GUI_FONT_BASE, s, rgba);
}

/* ---- public API ---------------------------------------------------------- */
void sage_demo_gui_apply_style(void) {
    GuiLoadStyleDefault();
    GuiSetStyle(DEFAULT, TEXT_SIZE, DEMO_GUI_FONT_BASE);
    GuiSetStyle(DEFAULT, TEXT_SPACING, 0);
    /* SAGE HUD palette (matches sage_ui panels: deep navy, sky-blue accents). */
    GuiSetStyle(DEFAULT, BORDER_COLOR_NORMAL, (int)0x3C5A8CFFu);
    GuiSetStyle(DEFAULT, BASE_COLOR_NORMAL, (int)0x1C2638E6u);
    GuiSetStyle(DEFAULT, TEXT_COLOR_NORMAL, (int)0xD8E6F5FFu);
    GuiSetStyle(DEFAULT, BORDER_COLOR_FOCUSED, (int)0x6EC8FFFFu);
    GuiSetStyle(DEFAULT, BASE_COLOR_FOCUSED, (int)0x2A3C5AF0u);
    GuiSetStyle(DEFAULT, TEXT_COLOR_FOCUSED, (int)0xFFFFFFFFu);
    GuiSetStyle(DEFAULT, BORDER_COLOR_PRESSED, (int)0xFFC85AFFu);
    GuiSetStyle(DEFAULT, BASE_COLOR_PRESSED, (int)0x3A5078FFu);
    GuiSetStyle(DEFAULT, TEXT_COLOR_PRESSED, (int)0xFFE6AAFFu);
    GuiSetStyle(DEFAULT, BORDER_COLOR_DISABLED, (int)0x30384AFFu);
    GuiSetStyle(DEFAULT, BASE_COLOR_DISABLED, (int)0x181E2AC0u);
    GuiSetStyle(DEFAULT, TEXT_COLOR_DISABLED, (int)0x6A7488FFu);
    GuiSetStyle(DEFAULT, BACKGROUND_COLOR, (int)0x121A28D9u);
    GuiSetStyle(DEFAULT, LINE_COLOR, (int)0x6EC8FFFFu);
    g_styled = 1;
}

void sage_demo_gui_begin(SageUiContext* ui, const SageInput* input, int32_t viewport_w, int32_t viewport_h) {
    g_ui = ui;
    g_in = input;
    if (viewport_w > 0) g_view_w = viewport_w;
    if (viewport_h > 0) g_view_h = viewport_h;
    g_captured_prev = g_captured_now;
    g_captured_now = 0;
    if (!g_styled) sage_demo_gui_apply_style();
}

void sage_demo_gui_end(void) {
    if (g_ui) sage_ui_set_scissor(g_ui, NULL);
    g_ui = NULL;
    g_in = NULL;
}

int sage_demo_gui_pointer_captured(void) {
    return g_captured_now || g_captured_prev;
}
