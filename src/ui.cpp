#include "ui.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>
#include <map>

namespace ui {

Fonts fonts;

namespace {

Palette now;               // on screen, on its way to the target
bool first = true;
double movingUntil = 0;
std::string artKey;
std::string helpTitle, help;
float rowWidth = 0;
bool enterRows = false, leftUsed = false, rowFocused = false;

double seconds() { return double(SDL_GetTicksNS()) / 1e9; }

ImU32 pack(const float c[3], float a) {
	return IM_COL32(int(std::clamp(c[0], 0.f, 1.f) * 255 + 0.5f), int(std::clamp(c[1], 0.f, 1.f) * 255 + 0.5f),
	                int(std::clamp(c[2], 0.f, 1.f) * 255 + 0.5f), int(std::clamp(a, 0.f, 1.f) * 255 + 0.5f));
}

ImU32 mix(const float a[3], const float b[3], float t, float alpha = 1) {
	float c[3];
	for (int i = 0; i < 3; i++) c[i] = a[i] + (b[i] - a[i]) * t;
	return pack(c, alpha);
}

const float kWhite[3] = {1, 1, 1}, kBlack[3] = {0, 0, 0};

/// 0…1, easing towards 1 while `on`: one per item, kept by its ID.
float ease(ImGuiID id, bool on, float speed = 14) {
	static std::map<ImGuiID, float> values;
	float &v = values[id];
	float target = on ? 1.f : 0.f, dt = std::min(ImGui::GetIO().DeltaTime, 0.05f);
	if (std::fabs(target - v) < 0.01f) v = target;
	else { v += (target - v) * (1 - std::exp(-speed * dt)); keepAnimating(); }
	return v;
}

float scaleFactor() {
	const ImVec2 s = ImGui::GetMainViewport()->Size;
	return std::max(0.3f, std::min(s.x / 1920.f, s.y / 1080.f));
}

/// Linear interpolation over (position, value) stops.
float stops(const float (*s)[2], int n, float x) {
	if (x <= s[0][0]) return s[0][1];
	for (int i = 1; i < n; i++)
		if (x <= s[i][0]) return s[i - 1][1] + (s[i][1] - s[i - 1][1]) * (x - s[i - 1][0]) / (s[i][0] - s[i - 1][0]);
	return s[n - 1][1];
}

} // namespace

// MARK: - Colours

static void toHSV(float r, float g, float b, float &h, float &s, float &v) { ImGui::ColorConvertRGBtoHSV(r, g, b, h, s, v); }

static void fromHLS(float h, float l, float s, float out[3]) {
	auto f = [&](float t) {
		float m2 = l <= 0.5f ? l * (1 + s) : l + s - l * s, m1 = 2 * l - m2;
		t = t - std::floor(t);
		if (t < 1 / 6.f) return m1 + (m2 - m1) * t * 6;
		if (t < 0.5f) return m2;
		if (t < 2 / 3.f) return m1 + (m2 - m1) * (2 / 3.f - t) * 6;
		return m1;
	};
	out[0] = f(h + 1 / 3.f);
	out[1] = f(h);
	out[2] = f(h - 1 / 3.f);
}

static float luminance(const float c[3]) {
	auto l = [](float x) { return x <= 0.04045f ? x / 12.92f : std::pow((x + 0.055f) / 1.055f, 2.4f); };
	return 0.2126f * l(c[0]) + 0.7152f * l(c[1]) + 0.0722f * l(c[2]);
}

Palette paletteFrom(const uint8_t *px, int w, int h) {
	Palette p;
	if (!px || w < 4 || h < 4) return p;
	// The vivid colour that fills the most of the picture, by hue.
	struct Bin { double weight = 0, h = 0, s = 0; } bins[18];
	double left[3] = {0, 0, 0};
	int leftCount = 0, step = std::max(1, std::min(w, h) / 64);
	for (int y = 0; y < h; y += step)
		for (int x = 0; x < w; x += step) {
			const uint8_t *q = px + (size_t(y) * w + x) * 4;
			float hh, s, v;
			toHSV(q[0] / 255.f, q[1] / 255.f, q[2] / 255.f, hh, s, v);
			Bin &b = bins[std::min(17, int(hh * 18))];
			double k = double(s) * s * v;
			b.weight += k; b.h += hh * k; b.s += s * k;
			if (x < w * 0.3f) { for (int i = 0; i < 3; i++) left[i] += q[i] / 255.0; leftCount++; }
		}
	const Bin *best = &bins[0];
	for (auto &b : bins) if (b.weight > best->weight) best = &b;
	if (best->weight <= 0.0001) return p; // no colour at all: keep LANPlay's own
	float hue = float(best->h / best->weight), sat = float(best->s / best->weight);
	// The background continues the left edge of the cover, darkened.
	float lh, ls, lv;
	toHSV(float(left[0] / leftCount), float(left[1] / leftCount), float(left[2] / leftCount), lh, ls, lv);
	if (ls < 0.12f) { lh = hue; ls = 0.25f; }
	ImGui::ColorConvertHSVtoRGB(lh, std::min(0.62f, ls + 0.15f), 0.13f, p.base[0], p.base[1], p.base[2]);
	ImGui::ColorConvertHSVtoRGB(lh, std::min(0.60f, ls + 0.10f), 0.26f, p.mid[0], p.mid[1], p.mid[2]);
	// The light: lightened until it reads on the background (8:1).
	float l = 0.6f, s = std::clamp(sat, 0.35f, 0.8f);
	fromHLS(hue, l, s, p.luz);
	while ((luminance(p.luz) + 0.05f) / (luminance(p.base) + 0.05f) < 8 && l < 0.92f) fromHLS(hue, l += 0.02f, s, p.luz);
	return p;
}

ImU32 base(float a) { return pack(now.base, a); }
ImU32 mid(float a) { return pack(now.mid, a); }
ImU32 luz(float a) { return pack(now.luz, a); }
ImU32 mixLuz(float t) { return mix(now.base, now.luz, t); }
ImU32 soft() { return mix(now.mid, kWhite, 0.74f); }

// MARK: - Frame

float U(float v) { return v * scaleFactor(); }
void keepAnimating() { movingUntil = seconds() + 0.1; }
bool animating() { return seconds() < movingUntil; }

void frame(const Palette &target) {
	// X and B are ours: Dear ImGui would use them to switch windows and to drop the focus. In a dialog
	// or a text field B stays with it.
	ImGuiContext &g = *ImGui::GetCurrentContext();
	const ImGuiID owner = ImHashStr("lanplay");
	ImGui::SetKeyOwner(ImGuiKey_GamepadFaceLeft, owner);
	if (g.OpenPopupStack.Size == 0 && g.ActiveId == 0) {
		ImGui::SetKeyOwner(ImGuiKey_GamepadFaceRight, owner);
		ImGui::SetKeyOwner(ImGuiKey_Escape, owner);
	}
	if (first) { now = target; first = false; }
	if (now == target) return;
	float k = 1 - std::exp(-7 * std::min(ImGui::GetIO().DeltaTime, 0.05f)), far = 0;
	float *a = now.base;
	const float *b = target.base;
	for (int i = 0; i < 9; i++) { far = std::max(far, std::fabs(b[i] - a[i])); a[i] += (b[i] - a[i]) * k; }
	if (far < 0.004f) now = target;
	keepAnimating();
}

float designWidth() { return ImGui::GetMainViewport()->Size.x / scaleFactor(); }
float designHeight() { return ImGui::GetMainViewport()->Size.y / scaleFactor(); }

ImVec2 at(float x, float y) {
	const ImVec2 p = ImGui::GetMainViewport()->Pos;
	return ImVec2(p.x + U(x), p.y + U(y));
}

/// The cover at the right, drawn as a mesh so it can fade to the left and downwards without a mask.
static void drawArt(ImDrawList *dl, SDL_Texture *t, float strength) {
	static const float across[][2] = {{0.01f, 0}, {0.08f, 0.04f}, {0.18f, 0.14f}, {0.30f, 0.36f}, {0.44f, 0.69f}, {0.56f, 0.91f}, {0.66f, 1}};
	static const float down[][2] = {{0.34f, 1}, {0.48f, 0.72f}, {0.58f, 0.29f}, {0.68f, 0}};
	float tw = 1, th = 1;
	SDL_GetTextureSize(t, &tw, &th);
	float dw = designWidth(), dh = designHeight(), w = 1240 * dh / 1080, x0 = dw - w;
	const int nx = 32, ny = 30;
	float bottom = 0.68f;
	// Aspect fill at 107 % (covers have thin borders), a little above the middle.
	float scale = 1.07f * std::max(w / tw, dh / th), uw = w / (tw * scale), vh = dh / (th * scale);
	float u0 = (1 - uw) / 2, v0 = (1 - vh) * 0.12f;
	dl->PushTexture(ImTextureRef((ImTextureID)(intptr_t)t));
	dl->PrimReserve(nx * ny * 6, (nx + 1) * (ny + 1));
	unsigned int start = dl->_VtxCurrentIdx;
	for (int j = 0; j <= ny; j++)
		for (int i = 0; i <= nx; i++) {
			float fx = float(i) / nx, fy = bottom * j / ny;
			float alpha = strength * stops(across, 7, fx) * stops(down, 4, fy);
			dl->PrimWriteVtx(at(x0 + fx * w, fy * dh), ImVec2(u0 + fx * uw, v0 + fy * vh), IM_COL32(255, 255, 255, int(alpha * 255 + 0.5f)));
		}
	for (int j = 0; j < ny; j++)
		for (int i = 0; i < nx; i++) {
			unsigned int a = start + j * (nx + 1) + i, b = a + 1, c = a + nx + 1, d = c + 1;
			for (unsigned int k : {a, b, d, a, d, c}) dl->PrimWriteIdx(ImDrawIdx(k));
		}
	dl->PopTexture();
}

void artIs(const std::string &key) { artKey = key; }

void beginScreen(const char *name, SDL_Texture *art, float strength) {
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(vp->Pos);
	ImGui::SetNextWindowSize(vp->Size);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
	ImGui::PushStyleColor(ImGuiCol_WindowBg, base());
	ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings |
	                            ImGuiWindowFlags_NoBringToFrontOnFocus | ImGuiWindowFlags_NoScrollWithMouse);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
	// A new cover fades in over the old one's place.
	static std::string shown = "-";
	static float alpha = 0;
	static float level = 1;
	std::string key = art ? artKey : "-";
	if (key != shown) { shown = key; alpha = 0; }
	float dt = std::min(ImGui::GetIO().DeltaTime, 0.05f);
	if (alpha < 1) { alpha = std::min(1.f, alpha + dt / 0.3f); keepAnimating(); }
	if (std::fabs(level - strength) > 0.01f) { level += (strength - level) * (1 - std::exp(-10 * dt)); keepAnimating(); }
	else level = strength;
	if (art) drawArt(ImGui::GetWindowDrawList(), art, alpha * level);
}

// MARK: - Icons (24x24 strokes)

void icon(ImDrawList *dl, Icon which, ImVec2 p, float size, ImU32 c) {
	float k = size / 24, t = std::max(1.2f, 2.2f * k);
	auto P = [&](float x, float y) { return ImVec2(p.x + x * k, p.y + y * k); };
	auto line = [&](std::initializer_list<ImVec2> pts, bool closed = false) {
		for (auto &q : pts) dl->PathLineTo(P(q.x, q.y));
		dl->PathStroke(c, t, closed ? ImDrawFlags_Closed : 0);
	};
	const float pi = IM_PI;
	switch (which) {
		case Icon::Play: dl->AddTriangleFilled(P(8, 4.5f), P(20, 12), P(8, 19.5f), c); break;
		case Icon::Pad:
			dl->AddRect(P(2, 7), P(22, 17.5f), c, 5 * k, 0, t);
			line({{6, 12.2f}, {10, 12.2f}}); line({{8, 10.2f}, {8, 14.2f}});
			dl->AddCircleFilled(P(15.2f, 13.4f), 1.3f * k, c); dl->AddCircleFilled(P(18, 11), 1.3f * k, c);
			break;
		case Icon::Moon:
			dl->PathArcTo(P(12, 12), 8.6f * k, -0.10f * pi, 1.38f * pi, 28);
			dl->PathArcTo(P(16.2f, 7.4f), 6.6f * k, 1.11f * pi, 0.18f * pi, 20);
			dl->PathStroke(c, t, ImDrawFlags_Closed);
			break;
		case Icon::Globe:
			dl->AddCircle(P(12, 12), 9 * k, c, 0, t);
			dl->AddEllipse(P(12, 12), ImVec2(4 * k, 9 * k), c, 0, 0, t);
			line({{3, 12}, {21, 12}});
			break;
		case Icon::Console:
			dl->AddRect(P(7, 2.5f), P(17, 19), c, 3.2f * k, 0, t);
			line({{12, 6}, {12, 15.5f}});
			line({{5, 21.5f}, {19, 21.5f}});
			break;
		case Icon::Handheld:
			dl->AddRect(P(1.5f, 6.5f), P(22.5f, 17.5f), c, 3.4f * k, 0, t);
			dl->AddRect(P(7, 9), P(17, 15), c, 0, 0, t);
			dl->AddCircleFilled(P(4.4f, 10.6f), 1.1f * k, c); dl->AddCircleFilled(P(19.6f, 13.6f), 1.1f * k, c);
			break;
		case Icon::Search: dl->AddCircle(P(10.5f, 10.5f), 6.5f * k, c, 0, t); line({{15.4f, 15.4f}, {21, 21}}); break;
		case Icon::Plus: line({{12, 4}, {12, 20}}); line({{4, 12}, {20, 12}}); break;
		case Icon::Close: line({{5, 5}, {19, 19}}); line({{19, 5}, {5, 19}}); break;
		case Icon::Refresh:
			dl->PathArcTo(P(12, 12), 8 * k, -0.25f * pi, 1.35f * pi, 28); dl->PathStroke(c, t);
			dl->AddTriangleFilled(P(13.6f, 2.6f), P(21, 4.4f), P(16.4f, 9.8f), c);
			break;
		case Icon::More: for (float x : {5.f, 12.f, 19.f}) dl->AddCircleFilled(P(x, 12), 2 * k, c); break;
		case Icon::Star:
			for (int i = 0; i < 10; i++) {
				float a = -pi / 2 + i * pi / 5, r = i % 2 ? 4.2f : 10;
				dl->PathLineTo(P(12 + std::cos(a) * r, 12.6f + std::sin(a) * r));
			}
			dl->PathFillConcave(c);
			break;
		case Icon::None: break;
	}
}

// MARK: - Text

ImVec2 textSize(ImFont *f, float size, const std::string &s, float wrap) {
	return f->CalcTextSizeA(U(size), FLT_MAX, wrap, s.c_str(), s.c_str() + s.size());
}

ImVec2 text(ImFont *f, float size, ImVec2 pos, ImU32 color, const std::string &s, float wrap) {
	ImGui::GetWindowDrawList()->AddText(f, U(size), pos, color, s.c_str(), s.c_str() + s.size(), wrap);
	return textSize(f, size, s, wrap);
}

std::string fitted(ImFont *f, float size, const std::string &s, float width) {
	if (textSize(f, size, s).x <= width) return s;
	size_t cut = s.size();
	while (cut > 0) {
		cut--;
		while (cut > 0 && (s[cut] & 0xC0) == 0x80) cut--; // whole characters
		std::string t = s.substr(0, cut);
		while (!t.empty() && t.back() == ' ') t.pop_back();
		t += "…";
		if (textSize(f, size, t).x <= width) return t;
	}
	return "…";
}

// MARK: - Items

// With the controller only its item stands out; with the mouse, the one under it.
bool focused() { return ImGui::GetCurrentContext()->NavCursorVisible ? ImGui::IsItemFocused() : ImGui::IsItemHovered(); }

void focusHere() {
	// At once, not on the next frame as FocusItem() does: the old item would take the focus back meanwhile.
	ImGui::NavMoveRequestCancel();
	ImGui::SetFocusID(ImGui::GetItemID(), ImGui::GetCurrentWindow());
	ImGui::ScrollToItem(ImGuiScrollFlags_KeepVisibleEdgeY);
	ImGui::SetNavCursorVisible(true);
}

bool hit(const char *id, ImVec2 size) {
	ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0)); // the ring is ours
	bool r = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
	ImGui::PopStyleColor();
	return r;
}

void ring(ImVec2 a, ImVec2 b, float round) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	float g = U(2.5f), o = U(8);
	dl->AddRect(ImVec2(a.x - g, a.y - g), ImVec2(b.x + g, b.y + g), base(), round + g, 0, U(5));
	dl->AddRect(ImVec2(a.x - o, a.y - o), ImVec2(b.x + o, b.y + o), IM_COL32_WHITE, round + o, 0, U(6));
}

bool button(const char *id, const std::string &label, Icon ic, bool primary, float width, float height) {
	float size = height >= 88 ? 32 : 29, pad = height >= 88 ? 36 : 26, is = ic == Icon::None ? 0 : 36, gap = is && !label.empty() ? 16 : 0;
	ImVec2 ts = label.empty() ? ImVec2(0, 0) : textSize(fonts.bold, size, label);
	float inner = ts.x + U(is + gap);
	ImVec2 sz(width > 0 ? U(width) : inner + U(pad * 2), U(height)), p = ImGui::GetCursorScreenPos();
	bool pressed = hit(id, sz);
	bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0, hot = !disabled && focused();
	float grow = ease(ImGui::GetItemID(), hot) * 0.04f;
	ImVec2 q(p.x + sz.x, p.y + sz.y), e(sz.x * grow / 2, sz.y * grow / 2);
	ImVec2 a(p.x - e.x, p.y - e.y), b(q.x + e.x, q.y + e.y);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	float alpha = disabled ? 0.45f : 1;
	dl->AddRectFilled(a, b, primary ? luz(alpha) : mid(0.88f * alpha), (b.y - a.y) / 2);
	if (hot) ring(a, b, (b.y - a.y) / 2);
	ImU32 color = primary ? ink : disabled ? IM_COL32(255, 255, 255, 130) : IM_COL32_WHITE;
	std::string shown = width > 0 ? fitted(fonts.bold, size, label, sz.x - U(is + gap + 28)) : label;
	if (width > 0) inner = textSize(fonts.bold, size, shown).x + U(is + gap);
	float x = (p.x + q.x - inner) / 2, cy = (p.y + q.y) / 2;
	if (is) { icon(dl, ic, ImVec2(x, cy - U(is) / 2), U(is), color); x += U(is + gap); }
	if (!shown.empty()) text(fonts.bold, size, ImVec2(x, cy - ts.y / 2), color, shown);
	return pressed;
}

bool chip(const char *id, const std::string &label, bool on) {
	ImVec2 ts = textSize(fonts.semibold, 28, label), sz(ts.x + U(56), U(64)), p = ImGui::GetCursorScreenPos();
	bool pressed = hit(id, sz);
	ImVec2 q(p.x + sz.x, p.y + sz.y);
	ImGui::GetWindowDrawList()->AddRectFilled(p, q, on ? luz() : mid(0.8f), sz.y / 2);
	if (focused()) ring(p, q, sz.y / 2);
	text(fonts.semibold, 28, ImVec2(p.x + U(28), p.y + (sz.y - ts.y) / 2), on ? ink : IM_COL32_WHITE, label);
	return pressed;
}

static float key(ImVec2 p, const std::string &k, float size) { // the white button cap; returns its width
	float ts = textSize(fonts.bold, size * 0.58f, k).x, w = std::max(U(size), ts + U(size * 0.44f)), h = U(size);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	dl->AddRectFilled(p, ImVec2(p.x + w, p.y + h), IM_COL32_WHITE, h / 2);
	float th = textSize(fonts.bold, size * 0.58f, k).y;
	text(fonts.bold, size * 0.58f, ImVec2(p.x + (w - ts) / 2, p.y + (h - th) / 2), ink, k);
	return w;
}

int topBar(const std::vector<std::string> &tabs, int current, int battery, bool charging, const std::string &clock) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	int wanted = -1;
	float y = 40, h = 64;
	ImVec2 p = at(72, y);
	dl->AddRectFilled(ImVec2(p.x, p.y + U(h / 2 - 4)), ImVec2(p.x + U(44), p.y + U(h / 2 + 4)), luz(), U(4));
	ImVec2 name = textSize(fonts.title, 42, "LANPlay");
	text(fonts.title, 42, ImVec2(p.x + U(58), p.y + (U(h) - name.y) / 2), IM_COL32_WHITE, "LANPlay");
	float x = p.x + U(58) + name.x + U(40);
	x += key(ImVec2(x, p.y + U(11)), "LB", 42) + U(12);
	for (size_t i = 0; i < tabs.size(); i++) {
		ImVec2 ts = textSize(fonts.semibold, 28, tabs[i]), sz(ts.x + U(48), U(h));
		ImGui::SetCursorScreenPos(ImVec2(x, p.y));
		// With the controller the tabs are LB and RB: the stick stays in the screen's own items.
		ImGui::PushItemFlag(ImGuiItemFlags_NoNav, true);
		if (ImGui::InvisibleButton(tabs[i].c_str(), sz)) wanted = int(i);
		ImGui::PopItemFlag();
		bool on = int(i) == current, hot = ImGui::IsItemHovered();
		if (on || hot) dl->AddRectFilled(ImVec2(x, p.y), ImVec2(x + sz.x, p.y + sz.y), on ? mixLuz(0.24f) : mixLuz(0.12f), sz.y / 2);
		text(fonts.semibold, 28, ImVec2(x + U(24), p.y + (sz.y - ts.y) / 2), on ? IM_COL32_WHITE : soft(), tabs[i]);
		x += sz.x + U(12);
	}
	key(ImVec2(x, p.y + U(11)), "RB", 42);
	if (tabs.size() > 1 && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel) && !ImGui::GetIO().WantTextInput) {
		int n = int(tabs.size());
		if (ImGui::IsKeyPressed(ImGuiKey_GamepadL1, false) || ImGui::IsKeyPressed(ImGuiKey_Q, false)) wanted = (current + n - 1) % n;
		if (ImGui::IsKeyPressed(ImGuiKey_GamepadR1, false) || ImGui::IsKeyPressed(ImGuiKey_E, false)) wanted = (current + 1) % n;
	}
	// Battery and clock, over the art.
	std::string level = battery >= 0 ? std::to_string(battery) + "%" : "";
	float cw = textSize(fonts.semibold, 28, clock).x, lw = level.empty() ? 0 : textSize(fonts.semibold, 28, level).x + U(52 + 28);
	float w = cw + lw + U(48), th = textSize(fonts.semibold, 28, clock).y;
	ImVec2 r = at(designWidth() - 72, y), l(r.x - w, r.y);
	dl->AddRectFilled(l, ImVec2(r.x, r.y + U(h)), base(0.78f), U(h / 2));
	float cx = l.x + U(24), cy = l.y + U(h / 2);
	if (!level.empty()) {
		ImU32 color = battery <= 15 && !charging ? IM_COL32(255, 150, 120, 255) : IM_COL32_WHITE;
		ImVec2 a(cx, cy - U(11)), b(cx + U(38), cy + U(11));
		dl->AddRect(a, b, color, U(6), 0, U(2.6f));
		dl->AddRectFilled(ImVec2(b.x + U(2.5f), cy - U(4)), ImVec2(b.x + U(6), cy + U(4)), color, U(2));
		dl->AddRectFilled(ImVec2(a.x + U(5), a.y + U(5)), ImVec2(a.x + U(5) + (b.x - a.x - U(10)) * battery / 100.f, b.y - U(5)), charging ? luz() : color, U(2));
		text(fonts.semibold, 28, ImVec2(cx + U(52), cy - th / 2), color, level);
		cx += lw;
	}
	text(fonts.semibold, 28, ImVec2(cx, cy - th / 2), IM_COL32_WHITE, clock);
	return wanted;
}

std::string hintBar(const std::vector<Hint> &hints) {
	std::string tapped;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 a = at(0, designHeight() - 62), b = at(designWidth(), designHeight());
	dl->AddRectFilled(a, b, mix(now.base, kBlack, 0.1f, 0.94f));
	float x = a.x + U(72), cy = (a.y + b.y) / 2;
	for (auto &h : hints) {
		float from = x;
		x += key(ImVec2(x, cy - U(18)), h.key, 36) + U(12);
		ImVec2 ts = textSize(fonts.semibold, 26, h.label);
		text(fonts.semibold, 26, ImVec2(x, cy - ts.y / 2), IM_COL32_WHITE, h.label);
		ImGui::SetCursorScreenPos(ImVec2(from - U(12), a.y));
		if (ImGui::InvisibleButton(("hint" + std::string(h.key)).c_str(), ImVec2(x + ts.x - from + U(24), b.y - a.y))) tapped = h.key;
		x += ts.x + U(38);
	}
	return tapped;
}

void dragToScroll() {
	static ImGuiID area = 0; // where the finger went down
	static bool dragging = false;
	ImGuiContext &g = *ImGui::GetCurrentContext();
	ImGuiWindow *w = g.CurrentWindow;
	if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) {
		if (area == w->ID) { area = 0; dragging = false; }
		return;
	}
	if (ImGui::IsMouseClicked(ImGuiMouseButton_Left) && g.IO.MouseSource == ImGuiMouseSource_TouchScreen && w->ScrollMax.y > 0
	    && w->InnerRect.Contains(g.IO.MousePos) && ImGui::IsWindowHovered(ImGuiHoveredFlags_AllowWhenBlockedByActiveItem)) {
		area = w->ID;
		dragging = false;
	}
	if (area != w->ID) return;
	if (!dragging && std::fabs(g.IO.MousePos.y - g.IO.MouseClickedPos[0].y) > U(16)) {
		dragging = true;
		if (g.ActiveId) ImGui::ClearActiveID(); // scrolling, not pressing
	}
	if (dragging && g.IO.MouseDelta.y != 0) ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() - g.IO.MouseDelta.y, 0.f, w->ScrollMax.y));
	keepAnimating();
}

void wire(Wire state, const std::string &console, const std::string &label, float x, float y, float width) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 p = at(x, y);
	float end = p.x + U(width), cy = p.y + U(20), th = textSize(fonts.semibold, 28, console).y;
	icon(dl, Icon::Console, ImVec2(p.x, cy - U(20)), U(40), IM_COL32_WHITE);
	float left = p.x + U(54) + text(fonts.semibold, 28, ImVec2(p.x + U(54), cy - th / 2), IM_COL32_WHITE, console).x + U(26);
	icon(dl, Icon::Handheld, ImVec2(end - U(42), cy - U(21)), U(42), IM_COL32_WHITE);
	float lw = textSize(fonts.semibold, 28, label).x, right = end - U(42 + 16) - lw;
	text(fonts.semibold, 28, ImVec2(right, cy - th / 2), IM_COL32_WHITE, label);
	right -= U(26);
	float h = U(5), w = right - left;
	if (w <= U(20)) return;
	auto bar = [&](float a, float b, ImU32 c) { if (b > a) dl->AddRectFilled(ImVec2(a, cy - h), ImVec2(b, cy + h), c, h); };
	ImU32 track = mix(now.mid, kWhite, 0.06f, 0.9f);
	switch (state) {
		case Wire::On: bar(left, right, luz()); break;
		case Wire::Rest: bar(left, right, track); bar(left, left + w * 0.12f, luz()); break;
		case Wire::Away: for (float s = left; s < right; s += U(54)) bar(s, std::min(right, s + U(34)), luz()); break;
		case Wire::None: bar(left, right, track); break;
		case Wire::Going: {
			bar(left, right, track);
			float t = float(std::fmod(seconds(), 1.5) / 1.5);
			t = t * t * (3 - 2 * t);
			float a = left + w * (-0.38f + 1.40f * t);
			bar(std::max(left, a), std::min(right, a + w * 0.34f), luz());
			keepAnimating();
			break;
		}
	}
}

void cover(SDL_Texture *t, const std::string &name, ImVec2 a, ImVec2 b, float round, ImU32 tint) {
	ImDrawList *dl = ImGui::GetWindowDrawList();
	if (t) {
		float tw = 1, th = 1, w = b.x - a.x, h = b.y - a.y;
		SDL_GetTextureSize(t, &tw, &th);
		float k = std::max(w / tw, h / th), uw = w / (tw * k), vh = h / (th * k);
		dl->AddImageRounded(ImTextureRef((ImTextureID)(intptr_t)t), a, b, ImVec2((1 - uw) / 2, (1 - vh) / 2),
		                    ImVec2((1 + uw) / 2, (1 + vh) / 2), tint, round);
		return;
	}
	dl->AddRectFilled(a, b, mid(), round);
	if (name.empty()) return;
	dl->PushClipRect(a, b, true);
	float size = (b.x - a.x) >= U(150) ? 28.f : 20.f;
	text(fonts.semibold, size, ImVec2(a.x + U(16), a.y + U(16)), IM_COL32_WHITE, name, b.x - a.x - U(28));
	dl->PopClipRect();
}

// MARK: - Setting rows

const std::string &rowHelpTitle() { return helpTitle; }
const std::string &rowHelp() { return help; }

static bool leftPressed() {
	return ImGui::IsKeyPressed(ImGuiKey_LeftArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadLeft) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickLeft);
}
static bool rightPressed() {
	return ImGui::IsKeyPressed(ImGuiKey_RightArrow) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight) || ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight);
}

bool rowsLeft() { return rowFocused && !leftUsed && leftPressed(); }

void rowsBegin(float width, bool enter) {
	rowWidth = width;
	enterRows = enter;
	leftUsed = rowFocused = false;
	helpTitle.clear();
	help.clear();
}

/// The row's box; `drawn` gets the colours for its text. Returns whether it was pressed.
static bool row(const char *label, const char *explain, bool enabled, bool &hot, ImVec2 &a, ImVec2 &b) {
	ImGui::BeginDisabled(!enabled);
	ImVec2 p = ImGui::GetCursorScreenPos(), sz(U(rowWidth), U(86));
	std::string id = std::string("row:") + label;
	bool pressed = hit(id.c_str(), sz);
	if (enterRows && enabled) { focusHere(); enterRows = false; }
	if (ImGui::IsItemFocused()) rowFocused = true;
	hot = focused();
	ImGui::EndDisabled();
	a = p;
	b = ImVec2(p.x + sz.x, p.y + sz.y);
	ImGui::GetWindowDrawList()->AddRectFilled(a, b, hot ? IM_COL32_WHITE : mid(enabled ? 0.52f : 0.28f), U(18));
	if (hot || (helpTitle.empty() && ImGui::IsItemFocused())) { helpTitle = label; help = explain; }
	ImGui::SetCursorScreenPos(ImVec2(p.x, b.y + U(8)));
	return pressed;
}

static void rowLabel(const char *label, ImVec2 a, ImVec2 b, float right, bool hot, bool enabled) {
	ImU32 c = hot ? ink : enabled ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 130);
	std::string s = fitted(fonts.body, 31, label, right - a.x - U(28 + 20));
	float th = textSize(fonts.body, 31, s).y;
	text(fonts.body, 31, ImVec2(a.x + U(28), (a.y + b.y - th) / 2), c, s);
}

bool rowToggle(const char *label, bool &value, const char *explain, bool enabled) {
	bool hot;
	ImVec2 a, b;
	bool pressed = row(label, explain, enabled, hot, a, b);
	if (pressed) value = !value;
	float on = ease(ImGui::GetItemID(), value, 20);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 s(b.x - U(28 + 78), (a.y + b.y) / 2 - U(22)), e(s.x + U(78), s.y + U(44));
	ImU32 track = hot ? (value ? ink : IM_COL32(154, 152, 163, 255)) : value ? luz() : IM_COL32(119, 119, 119, 110);
	dl->AddRectFilled(s, e, track, U(22));
	dl->AddCircleFilled(ImVec2(s.x + U(22 + 34 * on), (s.y + e.y) / 2), U(16), !hot && value ? ink : IM_COL32_WHITE);
	rowLabel(label, a, b, s.x, hot, enabled);
	return pressed;
}

bool rowChoice(const char *label, int &index, const std::vector<std::string> &options, const char *explain, bool enabled) {
	bool hot;
	ImVec2 a, b;
	int n = int(options.size()), before = index;
	bool pressed = row(label, explain, enabled, hot, a, b);
	bool nav = ImGui::IsItemFocused();
	index = std::clamp(index, 0, std::max(0, n - 1));
	ImU32 c = hot ? ink : enabled ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 130);
	std::string v = n ? fitted(fonts.bold, 31, options[size_t(index)], U(rowWidth) * 0.5f) : "";
	ImVec2 ts = textSize(fonts.bold, 31, v);
	float cy = (a.y + b.y) / 2, x = b.x - U(28), k = U(9);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	auto arrow = [&](float cx, int dir, bool can) {
		ImU32 col = can ? c : (c & 0x00FFFFFF) | (70u << 24);
		dl->PathLineTo(ImVec2(cx - dir * k * 0.55f, cy - k));
		dl->PathLineTo(ImVec2(cx + dir * k * 0.55f, cy));
		dl->PathLineTo(ImVec2(cx - dir * k * 0.55f, cy + k));
		dl->PathStroke(col, U(4));
	};
	arrow(x - k, 1, index < n - 1);
	float tx = x - U(18 + 18) - ts.x;
	text(fonts.bold, 31, ImVec2(tx, cy - ts.y / 2), c, v);
	arrow(tx - U(24), -1, index > 0);
	rowLabel(label, a, b, tx - U(48), hot, enabled);
	if (!enabled || n < 2) return false;
	if (pressed) { // A, or a click: the next one; a click on the left arrow, the one before
		bool back = ImGui::GetIO().MouseReleased[0] && ImGui::GetIO().MousePos.x < tx && ImGui::GetIO().MousePos.x > tx - U(60);
		index = (index + (back ? n - 1 : 1)) % n;
	}
	if (nav) { // left and right change the value; at the first one, left goes back to the categories
		bool l = leftPressed(), r = rightPressed();
		if ((l && index > 0) || r) ImGui::NavMoveRequestCancel();
		if (l && index > 0) { index--; leftUsed = true; }
		if (r && index < n - 1) index++;
	}
	return index != before;
}

bool rowAction(const char *label, const std::string &value, const char *explain, bool enabled) {
	bool hot;
	ImVec2 a, b;
	bool pressed = row(label, explain, enabled, hot, a, b);
	float right = b.x - U(28);
	if (!value.empty()) {
		std::string v = fitted(fonts.semibold, 29, value, U(rowWidth) * 0.5f);
		ImVec2 ts = textSize(fonts.semibold, 29, v);
		text(fonts.semibold, 29, ImVec2(right - ts.x, (a.y + b.y - ts.y) / 2), hot ? ink : soft(), v);
		right -= ts.x;
	}
	rowLabel(label, a, b, right, hot, enabled);
	return pressed;
}

bool rowInput(const char *label, char *buffer, size_t size, const char *explain, int flags) {
	ImGuiContext &g = *ImGui::GetCurrentContext();
	std::string id = std::string("##row:") + label;
	ImGuiID itemID = ImGui::GetID(id.c_str());
	ImVec2 p = ImGui::GetCursorScreenPos(), b(p.x + U(rowWidth), p.y + U(86));
	bool hot = g.ActiveId == itemID || (g.NavCursorVisible ? g.NavId == itemID : g.HoveredIdPreviousFrame == itemID);
	ImGui::GetWindowDrawList()->AddRectFilled(p, b, hot ? IM_COL32_WHITE : mid(0.52f), U(18));
	float left = p.x + U(rowWidth * 0.42f), h = U(62);
	rowLabel(label, p, b, left, hot, true);
	ImGui::SetCursorScreenPos(ImVec2(left, (p.y + b.y - h) / 2));
	ImGui::PushFont(fonts.semibold, U(30) / ImGui::GetStyle().FontScaleDpi / ImGui::GetStyle().FontScaleMain);
	ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, U(14));
	ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(U(20), (h - ImGui::GetFontSize()) / 2));
	ImU32 field = hot ? IM_COL32(233, 231, 238, 255) : base(0.7f);
	for (ImGuiCol c : {ImGuiCol_FrameBg, ImGuiCol_FrameBgHovered, ImGuiCol_FrameBgActive}) ImGui::PushStyleColor(c, field);
	ImGui::PushStyleColor(ImGuiCol_Text, hot ? ink : IM_COL32_WHITE);
	ImGui::PushStyleColor(ImGuiCol_InputTextCursor, hot ? ink : IM_COL32_WHITE);
	ImGui::PushStyleColor(ImGuiCol_TextSelectedBg, luz(0.6f));
	ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
	ImGui::SetNextItemWidth(b.x - U(14) - left);
	bool changed = ImGui::InputText(id.c_str(), buffer, size, flags);
	if (enterRows) { focusHere(); enterRows = false; }
	if (ImGui::IsItemFocused()) rowFocused = true;
	if (ImGui::IsItemActive()) leftUsed = true; // the arrows move inside the text
	if (hot) { helpTitle = label; help = explain; }
	ImGui::PopStyleColor(7);
	ImGui::PopStyleVar(2);
	ImGui::PopFont();
	ImGui::SetCursorScreenPos(ImVec2(p.x, b.y + U(8)));
	return changed;
}

void rowNote(const std::string &s) {
	ImVec2 p = ImGui::GetCursorScreenPos();
	ImVec2 sz = text(fonts.body, 27, ImVec2(p.x + U(28), p.y + U(6)), soft(), s, U(rowWidth - 56));
	ImGui::Dummy(ImVec2(U(rowWidth), sz.y + U(20)));
	ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + sz.y + U(24)));
	ImGui::Dummy(ImVec2(0, 0));
	ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + sz.y + U(24)));
}

void rowHeading(const std::string &s) {
	ImVec2 p = ImGui::GetCursorScreenPos();
	text(fonts.title, 38, ImVec2(p.x + U(28), p.y + U(14)), IM_COL32_WHITE, s);
	ImGui::Dummy(ImVec2(U(rowWidth), U(66)));
	ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + U(70)));
}

} // namespace ui
