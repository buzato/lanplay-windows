#pragma once
// LANPlay's look: the game's cover lights the screen, and everything is drawn at 1920x1080 "design
// pixels" (U) scaled to the window. Only Dear ImGui and SDL here, no Windows: tools/preview draws the
// same screens on the Mac.
#include <SDL3/SDL.h>
#include <imgui.h>

#include <cstdint>
#include <string>
#include <vector>

namespace ui {

// MARK: - Colours

/// Three colours taken from a cover: the background, a step above it, and the light.
struct Palette {
	float base[3] = {0.050f, 0.078f, 0.130f}, mid[3] = {0.106f, 0.165f, 0.259f}, luz[3] = {0.560f, 0.760f, 1.0f};
	bool operator==(const Palette &o) const { return SDL_memcmp(this, &o, sizeof(*this)) == 0; }
};
/// Any thread. RGBA pixels, as decoded.
Palette paletteFrom(const uint8_t *rgba, int w, int h);

ImU32 base(float alpha = 1);
ImU32 mid(float alpha = 1);
ImU32 luz(float alpha = 1);
ImU32 mixLuz(float amount);            // `amount` of the light over the background
ImU32 soft();                          // secondary text
const ImU32 ink = IM_COL32(21, 19, 26, 255); // text on the light and on white

// MARK: - Frame

struct Fonts { ImFont *body = nullptr, *semibold = nullptr, *bold = nullptr, *title = nullptr; };
extern Fonts fonts;

/// Design pixels (the screen is 1920x1080) → window pixels.
float U(float v);
/// Once per frame, after ImGui::NewFrame(): moves the colours towards `target`.
void frame(const Palette &target);
/// Something is moving: draw the next frame soon instead of waiting for input.
bool animating();
void keepAnimating();

/// What the art shows (a game's ID): it only fades in again when this changes, not when a sharper copy arrives.
void artIs(const std::string &key);

/// A screen that fills the window, with the art at the right fading into the background. End with ImGui::End().
void beginScreen(const char *name, SDL_Texture *art, float artStrength = 1);
/// The top-left of the 1920x1080 area inside the window, and a design position in window pixels.
ImVec2 at(float x, float y);
float designWidth();                   // ≥ 1920 on wider windows
float designHeight();                  // ≥ 1080 on taller ones

// MARK: - Pieces

enum class Icon { None, Play, Pad, Moon, Globe, Console, Handheld, Search, Plus, Refresh, More, Star, Close };
void icon(ImDrawList *dl, Icon which, ImVec2 pos, float size, ImU32 color);

/// Text at a position (window pixels); returns its size. `wrap` in window pixels, 0 = one line.
ImVec2 text(ImFont *font, float size, ImVec2 pos, ImU32 color, const std::string &s, float wrap = 0);
ImVec2 textSize(ImFont *font, float size, const std::string &s, float wrap = 0);
/// One line, cut with "…" at `width`.
std::string fitted(ImFont *font, float size, const std::string &s, float width);

/// The white ring around the last item when the controller (or the mouse) is on it.
bool focused();
/// Puts the controller on the last item.
void focusHere();
/// An invisible item of our own (window pixels): clicked, tapped or chosen with A.
bool hit(const char *id, ImVec2 size);
void ring(ImVec2 a, ImVec2 b, float round);

/// A button of `height` design pixels at the cursor. `width` 0 = as wide as its label.
bool button(const char *id, const std::string &label, Icon ic = Icon::None, bool primary = false, float width = 0, float height = 92);
/// A small pill that can be on (filters).
bool chip(const char *id, const std::string &label, bool on);

/// The bar at the top: name, tabs (LB/RB), battery and clock. Returns the tab asked for, or -1.
int topBar(const std::vector<std::string> &tabs, int current, int battery, bool charging, const std::string &clock);
struct Hint { std::string key, label; };
/// The bottom bar; a tap on a hint counts as its button: returns that key ("B"), else "".
std::string hintBar(const std::vector<Hint> &hints);
/// Call right before the EndChild of a scrolling area: a finger drags it, and the drag does not press anything.
void dragToScroll();

enum class Wire { On, Rest, Away, None, Going };
/// The line between the console and the handheld: solid at home, dashed through the internet.
void wire(Wire state, const std::string &console, const std::string &label, float x, float y, float width);

/// A cover (or the game's name on a plain square), aspect-filled and rounded.
void cover(SDL_Texture *t, const std::string &name, ImVec2 a, ImVec2 b, float round, ImU32 tint = IM_COL32_WHITE);

// MARK: - Setting rows (full width of the current column)

/// Rows remember the explanation of the focused one for the panel at the right.
const std::string &rowHelpTitle();
const std::string &rowHelp();
/// `enter` puts the controller on the first row that can be used.
void rowsBegin(float width, bool enter = false);
/// The controller asked to go left and no row used it.
bool rowsLeft();
bool rowToggle(const char *label, bool &value, const char *help = "", bool enabled = true);
bool rowChoice(const char *label, int &index, const std::vector<std::string> &options, const char *help = "", bool enabled = true);
/// A row that does something; `value` is shown at the right.
bool rowAction(const char *label, const std::string &value = "", const char *help = "", bool enabled = true);
/// A text field; true while it is being changed.
bool rowInput(const char *label, char *text, size_t size, const char *help = "", int flags = 0);
void rowNote(const std::string &text);
void rowHeading(const std::string &text);

} // namespace ui
