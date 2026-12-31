// Test build only (scripts/tour.sh): walks through the screens on the real Windows renderer with made-up
// games, saves a picture of each, presses the navigation keys at random and quits. Never presses A, so it
// opens no session, sends nothing and wakes no console.
static int tourFrames = 0;

static void tourSave(const char *name) {
	SDL_Surface *s = SDL_RenderReadPixels(app.renderer, nullptr);
	if (!s) { SDL_Log("Passeio: sem imagem de %s: %s", name, SDL_GetError()); return; }
	SDL_SaveBMP(s, (prefFolder() + "tela-" + name + ".bmp").c_str());
	SDL_DestroySurface(s);
}

static void tourFrame() {
	static Uint64 last = 0, start = 0;
	static double worst = 0, sum = 0;
	static int shown = 0, stage = -1, count = 0;
	static uint32_t rng = 12345;
	auto random = [&] { rng = rng * 1664525u + 1013904223u; return rng >> 16; };
	static const bool light = SDL_getenv("TOUR_LEVE") != nullptr; // beside a session: no discovery, 60 fps, a shorter walk
	if (light) SDL_Delay(15);
	ui::keepAnimating();
	Uint64 now = SDL_GetTicksNS();
	if (last) { double ms = double(now - last) / 1e6; worst = std::max(worst, ms); sum += ms; count++; }
	last = now;
	if (!start) {
		start = now;
		SDL_SetWindowFullscreen(app.window, false);
		SDL_SetWindowBordered(app.window, false);
		SDL_SetWindowSize(app.window, 1920, 1080);
		auto totals = app.history.totals();
		std::lock_guard<std::mutex> g(app.libraryLock);
		for (auto &t : totals) {
			LibraryGame x;
			x.titleID = t.titleID; x.name = t.name; x.platform = "PS5"; x.minutesPlayed = t.seconds / 60; x.lastPlayed = t.last;
			if (!x.titleID.empty()) app.library.push_back(x);
		}
		for (int i = 0; i < 180; i++) {
			LibraryGame x;
			x.titleID = "TESTE" + std::to_string(10000 + i);
			x.name = i % 7 == 0 ? "Um nome de jogo bem comprido, com acentuação e ™ no fim, número " + std::to_string(i) : "Jogo de teste " + std::to_string(i);
			x.platform = i % 3 ? "PS5" : "PS4";
			x.minutesPlayed = i % 4 ? i * 37 : 0;
			x.lastPlayed = i % 4 ? 1.79e9 - i * 86400.0 : 0;
			app.library.push_back(x);
		}
	}
	struct Stage { const char *name; Screen screen; int category; };
	static const Stage stages[] = {
		{"inicio", Screen::Home, 0}, {"biblioteca", Screen::Library, 0}, {"sessoes", Screen::History, 0}, {"imagem", Screen::Settings, 0},
		{"som", Screen::Settings, 1}, {"controles", Screen::Settings, 2}, {"energia", Screen::Settings, 3}, {"barra", Screen::Settings, 4},
		{"perfis", Screen::Settings, 5}, {"clipes", Screen::Settings, 6}, {"psn", Screen::Settings, 7}, {"consoles", Screen::Settings, 8},
		{"lanplay", Screen::Settings, 9}, {"parear", Screen::Pair, 0}, {"sem-console", Screen::Home, 0}};
	const int n = int(SDL_arraysize(stages));
	if (stage < n) {
		shown++;
		static Uint64 since = 0;
		if (stage < 0 || now - since > (stage == 0 ? 6000 : 900) * SDL_NS_PER_MS) { // time for the pictures and the animations
			since = now;
			if (stage >= 0) {
				tourSave(stages[stage].name);
				SDL_Log("Passeio: %s, %.2f ms por quadro, pior %.1f ms", stages[stage].name, count ? sum / count : 0, worst);
			}
			stage++;
			shown = 0;
			if (stage < n) {
				app.screen = stages[stage].screen;
				settingsCategory = stages[stage].category;
				if (SDL_strcmp(stages[stage].name, "sem-console") == 0) app.store.consoles.clear();
			} else app.screen = Screen::Home;
		}
		if (shown == 5) worst = sum = count = 0;
		return;
	}
	// Random navigation, only the keys that move.
	static const ImGuiKey keys[] = {ImGuiKey_GamepadDpadUp, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadDpadDown, ImGuiKey_GamepadDpadRight,
	                                ImGuiKey_GamepadDpadLeft, ImGuiKey_GamepadR1, ImGuiKey_GamepadL1, ImGuiKey_GamepadFaceRight, ImGuiKey_GamepadFaceUp};
	static ImGuiKey held = ImGuiKey_None;
	auto &io = ImGui::GetIO();
	io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
	if (held != ImGuiKey_None) { io.AddKeyEvent(held, false); held = ImGuiKey_None; }
	else {
		held = keys[random() % SDL_arraysize(keys)];
		// In the settings, left and right change values: leave the ones that reach the hardware alone.
		if (app.screen == Screen::Settings && (held == ImGuiKey_GamepadDpadLeft || held == ImGuiKey_GamepadDpadRight)) held = ImGuiKey_GamepadDpadDown;
		if (app.screen == Screen::Pair) app.screen = Screen::Home;
		io.AddKeyEvent(held, true);
	}
	if (++tourFrames % 97 == 0) settingsCategory = int(random() % 10);
	if (tourFrames % 211 == 0) app.screen = random() % 2 ? Screen::Settings : Screen::Library;
	if (tourFrames == (light ? 1200 : 4000)) {
		tourSave("fim");
		SDL_Log("Passeio: terminou, %d quadros de botões ao acaso, pior %.1f ms, %.1f s no total", tourFrames, worst, double(now - start) / 1e9);
		quitLANPlay();
	}
}
