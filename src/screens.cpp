#include "screens.hpp"

#include <imgui_internal.h>

#include <algorithm>
#include <cmath>

using namespace ui;

namespace screens {

static bool backPressed() {
	return !ImGui::GetIO().WantTextInput && (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceRight, false) || ImGui::IsKeyPressed(ImGuiKey_Escape, false));
}

/// Hours, dots and names: the big title, smaller when long. Returns its height.
static float titleSize(const std::string &t, float width) {
	for (float s : {124.f, 100.f, 84.f}) {
		float h = textSize(fonts.title, s, t, U(width)).y;
		if (h <= U(s * 2.6f)) return s;
	}
	return 70;
}

// MARK: - Home

HomeAnswer home(const Home &v, Bar &bar) {
	HomeAnswer r;
	beginScreen("home", v.art);
	bool appearing = ImGui::IsWindowAppearing();
	bar.wanted = topBar(bar.tabs, bar.current, bar.battery, bar.charging, bar.clock);
	float dh = designHeight(), dw = designWidth(), down = dh - 1080; // taller windows: the lower half goes down

	// What happened, with its answers.
	if (!v.notice.text.empty()) {
		float x = 72, y = 132, wrap = std::min(dw - 144, 1100.f);
		ImVec2 ts = textSize(fonts.semibold, 28, v.notice.text, U(wrap));
		ImVec2 a = at(x - 14, y - 10), b(a.x + ts.x + U(28), a.y + ts.y + U(20));
		ImGui::GetWindowDrawList()->AddRectFilled(a, b, base(0.72f), U(20));
		text(fonts.semibold, 28, at(x, y), IM_COL32_WHITE, v.notice.text, U(wrap));
		ImGui::SetCursorScreenPos(ImVec2(at(x, 0).x, b.y + U(12)));
		for (size_t i = 0; i < v.notice.actions.size(); i++) {
			if (i) ImGui::SameLine(0, U(16));
			ImGui::PushID(int(i));
			if (chip("notice", v.notice.actions[i], i == 0)) r = {HomeAnswer::Notice, int(i)};
			ImGui::PopID();
		}
	}

	// Title, state and what can be done, sitting on the line.
	float bottom = 650 + down * 0.6f, size = titleSize(v.title, 900);
	float y = bottom - 92;
	ImVec2 p = at(72, y);
	ImGui::SetCursorScreenPos(p);
	bool primary = false;
	if (!v.primary.empty()) {
		primary = button("primary", v.primary, v.primaryIcon, true);
		if (appearing) focusHere();
	}
	if (primary) r.kind = HomeAnswer::Primary;
	if (!v.second.empty()) {
		ImGui::SameLine(0, U(20));
		if (button("second", v.second, v.secondIcon)) r.kind = HomeAnswer::Second;
	}
	if (!v.third.empty()) {
		ImGui::SameLine(0, U(20));
		if (button("third", v.third, v.thirdIcon)) r.kind = HomeAnswer::Third;
	}
	ImVec2 ss = textSize(fonts.body, 32, v.status, U(900));
	float statusY = p.y - U(34) - ss.y;
	text(fonts.body, 32, ImVec2(p.x, statusY), soft(), v.status, U(900));
	ImVec2 ts = textSize(fonts.title, size, v.title, U(900));
	text(fonts.title, size, ImVec2(p.x - U(size * 0.03f), statusY - U(14) - ts.y), IM_COL32_WHITE, v.title, U(900));

	wire(v.wire, v.console, v.wireLabel, 72, 700 + down * 0.6f, dw - 144);

	// The shelf: going down to it lands on the chosen game, and moving along it changes the screen.
	static bool inShelf = false;
	bool any = false;
	float cs = 196, gap = 22, sy = 792 + down * 0.8f;
	int fits = std::max(1, int((dw - 72 - 72 + gap) / (cs + gap)) - 1), n = std::min<int>(int(v.shelf.size()), fits);
	for (int i = 0; i < n; i++) {
		const Game &g = v.shelf[size_t(i)];
		ImVec2 a = at(72 + i * (cs + gap), sy), b(a.x + U(cs), a.y + U(cs));
		ImGui::SetCursorScreenPos(a);
		ImGui::PushID(i);
		bool pressed = hit("cover", ImVec2(U(cs), U(cs)));
		bool nav = ImGui::GetCurrentContext()->NavCursorVisible, here = ImGui::IsItemFocused() && nav;
		if (here) any = true;
		if (here && !inShelf && i != v.selected && v.selected < n) here = false; // came from above: see below
		if (inShelf == false && i == v.selected && ImGui::GetCurrentContext()->NavWindow == ImGui::GetCurrentWindow()) {
			ImGuiID id = ImGui::GetCurrentContext()->NavId;
			for (int k = 0; k < n && nav; k++) {
				ImGui::PopID(); ImGui::PushID(k);
				if (k != i && ImGui::GetID("cover") == id) { any = here = true; focusHere(); break; }
			}
			ImGui::PopID(); ImGui::PushID(i);
		}
		if (here && i != v.selected && r.kind == HomeAnswer::None) r = {HomeAnswer::Select, i};
		// A tap or a click on another game chooses it; on the chosen one, or with A, it opens.
		if (pressed) r = {here || i == v.selected ? HomeAnswer::Launch : HomeAnswer::Select, i};
		bool hot = here || (!nav && ImGui::IsItemHovered());
		float e = hot ? U(cs) * 0.035f : 0;
		a = ImVec2(a.x - e, a.y - e); b = ImVec2(b.x + e, b.y + e);
		cover(g.cover, g.name, a, b, U(18));
		ImDrawList *dl = ImGui::GetWindowDrawList();
		if (g.open) { // the game open on the console
			dl->PushClipRect(ImVec2(a.x, b.y - U(12)), b, true);
			dl->AddRectFilled(ImVec2(a.x, b.y - U(40)), b, luz(), U(18), ImDrawFlags_RoundCornersBottom);
			dl->PopClipRect();
		}
		if (hot) ring(a, b, U(18));
		else if (i == v.selected && n > 1) dl->AddRect(ImVec2(a.x - U(4), a.y - U(4)), ImVec2(b.x + U(4), b.y + U(4)), IM_COL32(255, 255, 255, 150), U(22), 0, U(3));
		ImGui::PopID();
	}
	if (n) {
		ImVec2 a = at(72 + n * (cs + gap), sy), b(a.x + U(cs), a.y + U(cs));
		ImGui::SetCursorScreenPos(a);
		if (hit("all", ImVec2(U(cs), U(cs)))) r.kind = HomeAnswer::All;
		bool hot = focused();
		if (hot && ImGui::GetCurrentContext()->NavCursorVisible) any = true;
		ImGui::GetWindowDrawList()->AddRectFilled(a, b, mid(0.88f), U(18));
		ImVec2 t = textSize(fonts.semibold, 30, "Ver tudo");
		text(fonts.semibold, 30, ImVec2((a.x + b.x - t.x) / 2, (a.y + b.y - t.y) / 2), IM_COL32_WHITE, "Ver tudo");
		if (hot) ring(a, b, U(18));
	}
	inShelf = any;

	std::vector<Hint> hints = {{"A", "Escolher"}, {"LB RB", "Trocar de aba"}};
	if (v.consoles > 1) hints.push_back({"X", "Trocar de console"});
	hints.push_back({"Menu", "Sair do LANPlay"});
	std::string tap = hintBar(hints);
	if (v.consoles > 1 && (tap == "X" || ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false))) r.kind = HomeAnswer::NextConsole;
	if (tap == "Menu" || ImGui::IsKeyPressed(ImGuiKey_GamepadStart, false)) r.kind = HomeAnswer::Quit;
	ImGui::End();
	return r;
}

// MARK: - The scrolling middle of a screen

static void middle(const char *id, float x, float width) {
	ImGui::SetCursorScreenPos(at(x, 132));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(16), U(18)));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(14), U(8)));
	ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
	ImGui::BeginChild(id, ImVec2(U(width), U(designHeight() - 132 - 62)), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
	                  ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleColor();
	if (std::fabs(ImGui::GetScrollY() - ImGui::GetCurrentWindow()->ScrollTarget.y) > 1 && ImGui::GetCurrentWindow()->ScrollTarget.y < FLT_MAX) keepAnimating();
}
static void middleEnd() {
	dragToScroll();
	ImGui::EndChild();
	ImGui::PopStyleVar(2);
}

// MARK: - Library

LibraryAnswer library(const Library &v, Bar &bar) {
	LibraryAnswer r;
	beginScreen("library", v.art, 0.12f);
	bool appearing = ImGui::IsWindowAppearing();
	bar.wanted = topBar(bar.tabs, bar.current, bar.battery, bar.charging, bar.clock);
	float dw = designWidth(), width = dw - 144 + 32;
	middle("games", 72 - 16, width);
	ImVec2 p = ImGui::GetCursorScreenPos();
	text(fonts.title, 60, p, IM_COL32_WHITE, "Biblioteca");
	// The search field and the filters, at the right.
	float x = p.x + U(width - 32);
	std::vector<float> w;
	for (auto &f : v.filters) { w.push_back(textSize(fonts.semibold, 28, f).x + U(56)); x -= w.back() + U(14); }
	x += U(14);
	if (v.search) {
		float sw = U(360);
		ImGui::SetCursorScreenPos(ImVec2(x - sw - U(14), p.y));
		ImGui::PushFont(fonts.semibold, U(28) / ImGui::GetStyle().FontScaleDpi / ImGui::GetStyle().FontScaleMain);
		ImGui::PushStyleVar(ImGuiStyleVar_FrameRounding, U(32));
		ImGui::PushStyleVar(ImGuiStyleVar_FramePadding, ImVec2(U(64), (U(64) - ImGui::GetFontSize()) / 2));
		ImGui::PushStyleColor(ImGuiCol_FrameBg, mid(0.8f));
		ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, mid());
		ImGui::PushStyleColor(ImGuiCol_FrameBgActive, mid());
		ImGui::PushStyleColor(ImGuiCol_TextDisabled, soft());
		ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0));
		ImGui::SetNextItemWidth(sw);
		if (ImGui::IsKeyPressed(ImGuiKey_GamepadFaceUp, false) && !ImGui::IsAnyItemActive()) ImGui::SetKeyboardFocusHere();
		ImGui::InputTextWithHint("##search", "Buscar", v.search, v.searchSize);
		ImVec2 a = ImGui::GetItemRectMin(), b = ImGui::GetItemRectMax();
		icon(ImGui::GetWindowDrawList(), Icon::Search, ImVec2(a.x + U(22), (a.y + b.y) / 2 - U(15)), U(30), IM_COL32_WHITE);
		if (focused() || ImGui::IsItemActive()) ring(a, b, U(32));
		ImGui::PopStyleColor(5);
		ImGui::PopStyleVar(2);
		ImGui::PopFont();
	}
	for (size_t i = 0; i < v.filters.size(); i++) {
		ImGui::SetCursorScreenPos(ImVec2(x, p.y));
		if (chip(v.filters[i].c_str(), v.filters[i], int(i) == v.filter)) r = {LibraryAnswer::Filter, int(i)};
		x += w[i] + U(14);
	}
	float top = p.y + U(100);
	if (!v.message.empty()) {
		ImVec2 ts = text(fonts.body, 32, ImVec2(p.x, top + U(20)), soft(), v.message, U(1000));
		if (!v.messageAction.empty()) {
			ImGui::SetCursorScreenPos(ImVec2(p.x, top + U(20) + ts.y + U(34)));
			if (button("message", v.messageAction, Icon::None, true)) r.kind = LibraryAnswer::MessageAction;
			if (appearing) focusHere();
		}
	} else {
		const int columns = std::max(3, int(std::lround((width - 32 + 28) / (272 + 28))));
		float gap = 28, card = (width - 32 - gap * (columns - 1)) / columns, rowH = card + 118;
		static ImGuiID last = 0;
		for (size_t i = 0; i < v.games.size(); i++) {
			Game g = v.games[i];
			ImVec2 a(p.x + U((card + gap) * float(int(i) % columns)), top + U(rowH * float(int(i) / columns)));
			ImVec2 b(a.x + U(card), a.y + U(card));
			ImGui::SetCursorScreenPos(a);
			ImGui::PushID(g.id.c_str());
			bool pressed = hit("game", ImVec2(U(card), U(card + 92)));
			if (i == 0 && appearing) focusHere();
			bool visible = ImGui::IsItemVisible(), hot = focused();
			if (hot && last != ImGui::GetItemID()) { last = ImGui::GetItemID(); if (r.kind == LibraryAnswer::None) r = {LibraryAnswer::Focus, int(i)}; }
			if (hot && ImGui::IsKeyPressed(ImGuiKey_GamepadFaceLeft, false)) r = {LibraryAnswer::Favorite, int(i)};
			if (pressed) r = {LibraryAnswer::Launch, int(i)};
			ImGui::PopID();
			if (!visible) continue;
			if (v.cover) g.cover = v.cover(g);
			float e = hot ? U(card) * 0.03f : 0;
			ImVec2 ca(a.x - e, a.y - e), cb(b.x + e, b.y + e);
			cover(g.cover, g.name, ca, cb, U(20));
			ImDrawList *dl = ImGui::GetWindowDrawList();
			if (g.open) {
				ImVec2 ts = textSize(fonts.bold, 25, "Aberto agora");
				ImVec2 q(ca.x + U(14), ca.y + U(14));
				dl->AddRectFilled(q, ImVec2(q.x + ts.x + U(28), q.y + ts.y + U(14)), luz(), U(24));
				text(fonts.bold, 25, ImVec2(q.x + U(14), q.y + U(7)), ink, "Aberto agora");
			}
			if (g.favorite) {
				ImVec2 q(cb.x - U(58), ca.y + U(14));
				dl->AddCircleFilled(ImVec2(q.x + U(22), q.y + U(22)), U(23), base(0.85f));
				icon(dl, Icon::Star, ImVec2(q.x + U(8), q.y + U(7)), U(28), luz());
			}
			if (hot) ring(ca, cb, U(20));
			text(fonts.semibold, 28, ImVec2(a.x, b.y + U(18)), IM_COL32_WHITE, fitted(fonts.semibold, 28, g.name, U(card)));
			text(fonts.body, 26, ImVec2(a.x, b.y + U(53)), soft(), fitted(fonts.body, 26, g.meta, U(card)));
		}
		if (v.games.empty()) text(fonts.body, 32, ImVec2(p.x, top + U(20)), soft(), v.loading ? "Carregando os seus jogos…" : "Nenhum jogo aqui.");
		ImGui::SetCursorScreenPos(ImVec2(p.x, top + U(rowH * float((int(v.games.size()) + columns - 1) / columns))));
		ImGui::Dummy(ImVec2(1, U(20)));
	}
	middleEnd();
	std::string tap = hintBar({{"A", "Abrir e jogar"}, {"X", "Favorito"}, {"Y", "Buscar"}, {"View", "Atualizar"}, {"B", "Voltar"}, {"LB RB", "Trocar de aba"}});
	if (tap == "View" || ImGui::IsKeyPressed(ImGuiKey_GamepadBack, false) || ImGui::IsKeyPressed(ImGuiKey_F5, false)) r.kind = LibraryAnswer::Reload;
	if ((tap == "B" || backPressed()) && r.kind == LibraryAnswer::None) r.kind = LibraryAnswer::Back;
	ImGui::End();
	return r;
}

// MARK: - Sessions

bool sessions(const Sessions &v, Bar &bar) {
	beginScreen("sessions", v.art, 0.12f);
	bool appearing = ImGui::IsWindowAppearing();
	bar.wanted = topBar(bar.tabs, bar.current, bar.battery, bar.charging, bar.clock);
	float width = designWidth() - 144 + 32, inner = width - 32;
	middle("sessions", 72 - 16, width);
	ImVec2 p = ImGui::GetCursorScreenPos();
	text(fonts.title, 60, p, IM_COL32_WHITE, v.title);
	float y = p.y + U(100);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	for (auto &t : v.totals) {
		cover(t.cover, "", ImVec2(p.x, y), ImVec2(p.x + U(96), y + U(96)), U(16));
		float cy = y + U(48), th = textSize(fonts.bold, 30, "A").y;
		text(fonts.bold, 30, ImVec2(p.x + U(124), cy - th / 2), IM_COL32_WHITE, fitted(fonts.bold, 30, t.name, U(420)));
		float a = p.x + U(572), b = p.x + U(inner - 238), w = std::max(U(30), (b - a) * t.share);
		dl->AddRectFilled(ImVec2(a, cy - U(15)), ImVec2(a + w, cy + U(15)), luz(), U(15));
		text(fonts.semibold, 30, ImVec2(p.x + U(inner - 210), cy - th / 2), IM_COL32_WHITE, t.time);
		y += U(114);
	}
	if (v.sessions.empty()) text(fonts.body, 32, ImVec2(p.x, y + U(10)), soft(), "Cada sessão aparece aqui quando termina.");
	else {
		const float at[5] = {0, 0.17f, 0.56f, 0.71f, 0.84f};
		const char *names[5] = {"Quando", "Jogo", "Duração", "Rede", "Atraso na tela"};
		y += U(30);
		for (int i = 0; i < 5; i++) text(fonts.body, 28, ImVec2(p.x + U(inner * at[i]), y), soft(), names[i]);
		y += U(52);
		for (auto &s : v.sessions) {
			dl->AddLine(ImVec2(p.x, y), ImVec2(p.x + U(inner), y), mid(), U(2));
			const std::string cells[5] = {s.when, s.game, s.length, s.network, s.screen};
			for (int i = 0; i < 5; i++) {
				float w = U(inner * ((i < 4 ? at[i + 1] : 1) - at[i]) - 20);
				if (y < dl->GetClipRectMax().y && y + U(70) > dl->GetClipRectMin().y)
					text(fonts.body, 28, ImVec2(p.x + U(inner * at[i]), y + U(15)), IM_COL32_WHITE, fitted(fonts.body, 28, cells[i], w));
			}
			y += U(64);
		}
	}
	ImGui::SetCursorScreenPos(p);
	ImGui::Dummy(ImVec2(U(inner), y - p.y + U(30)));
	// Nothing to choose here: the stick and the d-pad scroll.
	float d = 0;
	if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadDown) || ImGui::IsKeyPressed(ImGuiKey_DownArrow)) d += 200;
	if (ImGui::IsKeyPressed(ImGuiKey_GamepadDpadUp) || ImGui::IsKeyPressed(ImGuiKey_UpArrow)) d -= 200;
	auto &io = ImGui::GetIO();
	d += (ImGui::GetKeyData(ImGuiKey_GamepadLStickDown)->AnalogValue - ImGui::GetKeyData(ImGuiKey_GamepadLStickUp)->AnalogValue) * 1600 * std::min(io.DeltaTime, 0.05f);
	if (appearing) ImGui::SetScrollY(0);
	else if (d != 0) { ImGui::SetScrollY(std::clamp(ImGui::GetScrollY() + U(d), 0.f, ImGui::GetScrollMaxY())); keepAnimating(); }
	middleEnd();
	bool back = hintBar({{"B", "Voltar"}, {"LB RB", "Trocar de aba"}}) == "B" || backPressed();
	ImGui::End();
	return back;
}

// MARK: - Settings

// Between the categories and the rows Dear ImGui's own search misses when their heights do not match.
static bool toCategories = false, toRows = false;

int settingsBegin(const std::vector<std::string> &categories, int current, SDL_Texture *art, Bar &bar) {
	beginScreen("settings", art, 0.12f);
	// Just opened, or sent to a category from elsewhere ("Entrar na PSN"): the focus follows the category.
	static int shown = -1;
	bool appearing = ImGui::IsWindowAppearing() || current != shown;
	bar.wanted = topBar(bar.tabs, bar.current, bar.battery, bar.charging, bar.clock);
	int result = current;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	static bool inList = false;
	bool any = false;
	ImGuiContext &g = *ImGui::GetCurrentContext();
	for (size_t i = 0; i < categories.size(); i++) {
		ImVec2 a = at(72, 152 + float(i) * 82), sz(U(390), U(74)), b(a.x + sz.x, a.y + sz.y);
		ImGui::SetCursorScreenPos(a);
		ImGui::PushID(int(i));
		bool pressed = hit("category", sz);
		if ((appearing || toCategories) && int(i) == current) focusHere();
		bool here = ImGui::IsItemFocused() && g.NavCursorVisible;
		// Coming back from the rows lands on the category being shown; moving along the list shows each.
		if (here && !inList && int(i) != current && !appearing) {
			ImGui::PopID();
			ImGui::PushID(current);
			ImGui::SetFocusID(ImGui::GetID("category"), ImGui::GetCurrentWindow());
			ImGui::PopID();
			ImGui::PushID(int(i));
			any = true;
			here = false;
		}
		if (here) { any = true; if (!appearing) result = int(i); }
		if (here && !appearing && (ImGui::IsKeyPressed(ImGuiKey_RightArrow, false) || ImGui::IsKeyPressed(ImGuiKey_GamepadDpadRight, false) ||
		                           ImGui::IsKeyPressed(ImGuiKey_GamepadLStickRight, false))) { ImGui::NavMoveRequestCancel(); toRows = true; }
		if (pressed) { result = int(i); toRows = g.NavCursorVisible; }
		bool on = int(i) == current, hot = here || (!g.NavCursorVisible && ImGui::IsItemHovered());
		if (on || hot) dl->AddRectFilled(a, b, mixLuz(on ? 0.24f : 0.12f), U(18));
		if (hot) ring(a, b, U(18));
		ImVec2 ts = textSize(fonts.semibold, 31, categories[i]);
		text(fonts.semibold, 31, ImVec2(a.x + U(26), (a.y + b.y - ts.y) / 2), on || hot ? IM_COL32_WHITE : soft(), categories[i]);
		ImGui::PopID();
	}
	shown = result;
	inList = any || toCategories || appearing;
	toCategories = false;
	float x = 72 + 390 + 34, help = 400, w = designWidth() - 72 - help - 44 - x;
	middle(("rows" + std::to_string(current)).c_str(), x, w);
	rowsBegin(w - 32, toRows && result == current);
	if (result == current) toRows = false;
	return result;
}

bool settingsEnd() {
	if (rowsLeft()) { ImGui::NavMoveRequestCancel(); toCategories = true; keepAnimating(); }
	ImGui::Dummy(ImVec2(1, U(30)));
	middleEnd();
	float x = designWidth() - 72 - 400;
	if (!rowHelpTitle().empty()) {
		ImVec2 ts = text(fonts.title, 38, at(x, 156), IM_COL32_WHITE, rowHelpTitle(), U(400));
		ImVec2 q = at(x, 156);
		text(fonts.body, 29, ImVec2(q.x, q.y + ts.y + U(16)), soft(), rowHelp(), U(400));
	}
	std::string tap = hintBar({{"A", "Mudar"}, {"B", "Voltar"}, {"LB RB", "Trocar de aba"}});
	bool back = (tap == "B" || backPressed()) && !ImGui::IsPopupOpen("", ImGuiPopupFlags_AnyPopupId | ImGuiPopupFlags_AnyPopupLevel);
	ImGui::End();
	return back;
}

// MARK: - Connecting

bool connecting(const Connecting &v) {
	beginScreen("connecting", v.art);
	bool appearing = ImGui::IsWindowAppearing();
	float dw = designWidth(), down = designHeight() - 1080, line = 640 + down * 0.6f, size = titleSize(v.title, 900);
	ImVec2 ts = textSize(fonts.title, size, v.title, U(900)), p = at(72, line - 70);
	text(fonts.title, size, ImVec2(p.x - U(size * 0.03f), p.y - ts.y), IM_COL32_WHITE, v.title, U(900));
	wire(Wire::Going, v.console, v.wireLabel, 72, line, dw - 144);
	ImDrawList *dl = ImGui::GetWindowDrawList();
	ImVec2 q = at(72, line + 96);
	for (size_t i = 0; i < v.steps.size(); i++) {
		bool done = int(i) < v.step, active = int(i) == v.step;
		ImU32 c = done || active ? IM_COL32_WHITE : IM_COL32(255, 255, 255, 150);
		ImVec2 m(q.x + U(17), q.y + U(20));
		if (done) {
			dl->AddCircleFilled(m, U(17), luz());
			dl->PathLineTo(ImVec2(m.x - U(7), m.y)); dl->PathLineTo(ImVec2(m.x - U(2), m.y + U(6))); dl->PathLineTo(ImVec2(m.x + U(8), m.y - U(6)));
			dl->PathStroke(ink, U(4));
		} else dl->AddCircle(m, U(15), c, 0, U(4));
		ImVec2 s = text(active ? fonts.bold : fonts.semibold, 30, ImVec2(q.x + U(48), q.y + U(1)), c, v.steps[i]);
		q.x += U(48) + s.x + U(46);
	}
	if (!v.detail.empty()) text(fonts.body, 28, at(72, line + 160), soft(), v.detail, U(1100));
	ImGui::SetCursorScreenPos(at(72, line + 238));
	bool r = button("cancel", "Cancelar");
	if (appearing) focusHere();
	if (hintBar({{"B", "Cancelar"}}) == "B" || backPressed()) r = true;
	ImGui::End();
	return r;
}

// MARK: - Menu over the game

static int menuAnswer = 0;
static bool menuOpening = false;

int gameMenuBegin(const GameMenu &v) {
	const float w = 680;
	float dw = designWidth(), dh = designHeight();
	ImVec2 a = at(dw - w, 0), b = at(dw, dh);
	static float slide = 0;
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	ImGui::SetNextWindowPos(vp->Pos);
	ImGui::SetNextWindowSize(vp->Size);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(0, 0));
	ImGui::PushStyleColor(ImGuiCol_WindowBg, IM_COL32(0, 0, 0, 0));
	ImGui::Begin("gameMenu", nullptr, ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
	bool appearing = ImGui::IsWindowAppearing();
	menuOpening = appearing;
	if (appearing) slide = 1;
	slide *= std::exp(-16 * std::min(ImGui::GetIO().DeltaTime, 0.05f));
	if (slide > 0.004f) keepAnimating(); else slide = 0;
	float dx = U(120) * slide, x = dw - w + 48, inner = w - 96;
	menuAnswer = 0;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	dl->AddRectFilled(ImVec2(a.x + dx, a.y), ImVec2(b.x + dx, b.y), base());
	auto pos = [&](float px, float py) { ImVec2 p = at(px, py); return ImVec2(p.x + dx, p.y); };
	text(fonts.title, 52, pos(x, 40), IM_COL32_WHITE, fitted(fonts.title, 52, v.title, U(inner)));
	text(fonts.body, 28, pos(x, 104), soft(), fitted(fonts.body, 28, v.status, U(inner)));
	const std::string values[3] = {v.network, v.screen, v.picture};
	const char *names[3] = {"rede", "na tela", "imagem"};
	for (int i = 0; i < 3; i++) {
		float cx = x + inner / 3 * float(i);
		text(fonts.title, 46, pos(cx, 158), IM_COL32_WHITE, values[i]);
		text(fonts.body, 26, pos(cx, 212), soft(), names[i]);
	}
	if (dx < 1) wire(v.wire, v.console, v.wireLabel, x, 262, inner);
	ImGui::SetCursorScreenPos(pos(x, 326));
	if (button("continue", "Continuar", Icon::Play, true, inner, 82)) menuAnswer = 1;
	if (appearing) focusHere();
	// The rows scroll when there are many; leaving stays in sight.
	ImGui::SetCursorScreenPos(pos(x - 16, 418));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(16), U(14)));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(12), U(8)));
	ImGui::PushStyleColor(ImGuiCol_ChildBg, IM_COL32(0, 0, 0, 0));
	ImGui::BeginChild("menuRows", ImVec2(U(inner + 32), U(dh - 62 - 118 - 418)), ImGuiChildFlags_AlwaysUseWindowPadding | ImGuiChildFlags_NavFlattened,
	                  ImGuiWindowFlags_NoScrollbar);
	ImGui::PopStyleColor();
	rowsBegin(inner);
	return 0;
}

int gameMenuEnd() {
	ImGui::Dummy(ImVec2(1, U(10)));
	dragToScroll();
	ImGui::EndChild();
	ImGui::PopStyleVar(2);
	const float w = 680, inner = w - 96, x = designWidth() - w + 48, y = designHeight() - 62 - 104;
	ImGui::SetCursorScreenPos(at(x, y));
	if (button("leave", "Sair", Icon::None, false, inner * 0.32f, 82)) menuAnswer = 2;
	ImGui::SetCursorScreenPos(at(x + inner * 0.32f + 12, y));
	if (button("rest", "Sair e pôr em repouso", Icon::Moon, false, inner * 0.68f - 12, 82)) menuAnswer = 3;
	ImDrawList *dl = ImGui::GetWindowDrawList();
	dl->PushClipRect(at(designWidth() - w, designHeight() - 62), at(designWidth(), designHeight()), false);
	ImVec2 q = at(x, designHeight() - 56);
	text(fonts.semibold, 26, ImVec2(q.x, q.y + U(8)), soft(), "B volta ao jogo");
	dl->PopClipRect();
	ImGui::SetCursorScreenPos(q);
	if (ImGui::InvisibleButton("continue", ImVec2(U(inner), U(52)))) menuAnswer = 1;
	if (backPressed() && !menuAnswer && !menuOpening) menuAnswer = 1; // the Esc that opened it does not close it
	ImGui::End();
	return menuAnswer;
}

// MARK: - Panels

static bool panelOpening = false;

void panelBegin(const char *name, const std::string &title, const std::string &body, float width) {
	const ImGuiViewport *vp = ImGui::GetMainViewport();
	const float pad = 44;
	ImGui::GetBackgroundDrawList()->AddRectFilled(vp->Pos, ImVec2(vp->Pos.x + vp->Size.x, vp->Pos.y + vp->Size.y), IM_COL32(0, 0, 0, 110));
	ImGui::SetNextWindowPos(vp->GetCenter(), ImGuiCond_Always, ImVec2(0.5f, 0.5f));
	ImGui::SetNextWindowSizeConstraints(ImVec2(U(width), 0), ImVec2(U(width), vp->Size.y - U(60)));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, U(34));
	ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0);
	ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(U(pad), U(pad)));
	ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(U(12), U(8)));
	ImGui::PushStyleColor(ImGuiCol_WindowBg, base());
	ImGui::Begin(name, nullptr, ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoCollapse |
	                            ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_AlwaysAutoResize);
	ImGui::PopStyleColor();
	ImGui::PopStyleVar(3);
	panelOpening = ImGui::IsWindowAppearing();
	if (panelOpening) keepAnimating(); // its size is only known on the next frame
	float inner = width - pad * 2;
	ImVec2 p = ImGui::GetCursorScreenPos();
	ImVec2 ts = text(fonts.title, 52, p, IM_COL32_WHITE, title, U(inner));
	float h = ts.y + U(14);
	if (!body.empty()) h += text(fonts.body, 28, ImVec2(p.x, p.y + h), soft(), body, U(inner)).y + U(24);
	ImGui::Dummy(ImVec2(U(inner), h));
	ImGui::SetCursorScreenPos(ImVec2(p.x, p.y + h));
	rowsBegin(inner, panelOpening);
}

bool panelEnd() {
	ImGui::Dummy(ImVec2(1, 1));
	bool back = backPressed() && !panelOpening;
	ImGui::End();
	ImGui::PopStyleVar();
	return back;
}

void toast(const std::string &s, float bottom) {
	ImVec2 ts = textSize(fonts.bold, 29, s, U(1200)), c = at(designWidth() / 2, designHeight() - bottom);
	ImVec2 a(c.x - ts.x / 2 - U(34), c.y - ts.y - U(36)), b(c.x + ts.x / 2 + U(34), c.y);
	ImDrawList *dl = ImGui::GetForegroundDrawList();
	dl->AddRectFilled(a, b, IM_COL32_WHITE, std::min((b.y - a.y) / 2, U(40)));
	dl->AddText(fonts.bold, U(29), ImVec2(a.x + U(34), a.y + U(18)), ink, s.c_str(), nullptr, U(1200));
}

} // namespace screens
