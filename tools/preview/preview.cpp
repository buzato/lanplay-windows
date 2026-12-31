// Draws LANPlay's screens with sample data on the Mac, to PNG files, and walks them with the controller:
//   tools/preview/run.sh <folder with covers (BMP) and jogos.txt> <output folder> [width height]
// jogos.txt has one "file|name|meta" per line. No Windows, no console, no account.
#include "../../src/screens.hpp"

#include <imgui_impl_sdlrenderer3.h>
#include <imgui_internal.h>

#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <functional>
#include <map>

using namespace screens;

static SDL_Renderer *renderer;
static SDL_Surface *canvas;
static std::string out;
static std::vector<Game> games;
static std::map<std::string, ui::Palette> palettes;
static int failures = 0;

static void frameOf(const ui::Palette &p, const std::function<void()> &draw) {
	ImGuiIO &io = ImGui::GetIO();
	io.DeltaTime = 1 / 30.f;
	ImGui_ImplSDLRenderer3_NewFrame();
	ImGui::NewFrame();
	ui::frame(p);
	draw();
	ImGui::Render();
}

/// Only what is saved is rasterised: the walks in between are just the interface's logic.
static void raster() {
	SDL_SetRenderDrawColor(renderer, 0, 0, 0, 255);
	SDL_RenderClear(renderer);
	ImGui_ImplSDLRenderer3_RenderDrawData(ImGui::GetDrawData(), renderer);
	SDL_RenderPresent(renderer);
}

static void press(const ui::Palette &p, const std::function<void()> &draw, ImGuiKey key) {
	ImGui::GetIO().AddKeyEvent(key, true);
	frameOf(p, draw);
	frameOf(p, draw);
	ImGui::GetIO().AddKeyEvent(key, false);
	for (int i = 0; i < 4; i++) frameOf(p, draw);
}

static void save(const std::string &name) {
	raster();
	SDL_SaveBMP(canvas, (out + "/" + name + ".bmp").c_str());
	printf("%s\n", name.c_str());
}

static void check(bool ok, const std::string &what) {
	printf("  %s %s\n", ok ? "ok  " : "ERRO", what.c_str());
	if (!ok) failures++;
}

int main(int argc, char **argv) {
	if (argc < 3) return 2;
	std::string folder = argv[1];
	out = argv[2];
	int w = argc > 4 ? atoi(argv[3]) : 1920, h = argc > 4 ? atoi(argv[4]) : 1080;
	canvas = SDL_CreateSurface(w, h, SDL_PIXELFORMAT_RGBA32);
	renderer = SDL_CreateSoftwareRenderer(canvas);
	ImGui::CreateContext();
	ImGuiIO &io = ImGui::GetIO();
	io.IniFilename = nullptr;
	io.DisplaySize = ImVec2(float(w), float(h));
	io.ConfigFlags |= ImGuiConfigFlags_NavEnableGamepad | ImGuiConfigFlags_NavEnableKeyboard;
	io.BackendFlags |= ImGuiBackendFlags_HasGamepad;
	ImGui_ImplSDLRenderer3_Init(renderer);
	const char *fontDir = getenv("LANPLAY_FONTS");
	auto font = [&](const char *file, const char *fallback, int index) {
		ImFontConfig c;
		std::string path = fontDir ? std::string(fontDir) + "/" + file : "";
		if (path.empty() || !SDL_GetPathInfo(path.c_str(), nullptr)) { path = fallback; c.FontNo = index; }
		return io.Fonts->AddFontFromFileTTF(path.c_str(), 28, &c);
	};
	ui::fonts.body = font("SofiaSans-Medium.ttf", "/System/Library/Fonts/Avenir Next.ttc", 5);
	ui::fonts.semibold = font("SofiaSans-SemiBold.ttf", "/System/Library/Fonts/Avenir Next.ttc", 2);
	ui::fonts.bold = font("SofiaSans-Bold.ttf", "/System/Library/Fonts/Avenir Next.ttc", 0);
	ui::fonts.title = font("SofiaSansSemiCondensed-ExtraBold.ttf", "/System/Library/Fonts/Avenir Next Condensed.ttc", 0);

	std::ifstream list(folder + "/jogos.txt");
	for (std::string line; std::getline(list, line);) {
		size_t a = line.find('|'), b = line.find('|', a + 1);
		if (a == std::string::npos || b == std::string::npos) continue;
		Game g;
		g.id = line.substr(0, a);
		g.name = line.substr(a + 1, b - a - 1);
		g.meta = line.substr(b + 1);
		if (SDL_Surface *s = SDL_LoadBMP((folder + "/" + g.id + ".bmp").c_str())) {
			SDL_Surface *rgba = SDL_ConvertSurface(s, SDL_PIXELFORMAT_RGBA32);
			palettes[g.id] = ui::paletteFrom((const uint8_t *)rgba->pixels, rgba->w, rgba->h);
			g.cover = SDL_CreateTextureFromSurface(renderer, rgba);
			SDL_SetTextureScaleMode(g.cover, SDL_SCALEMODE_LINEAR);
			SDL_DestroySurface(rgba);
			SDL_DestroySurface(s);
		}
		games.push_back(g);
	}
	if (games.size() < 8) { printf("poucos jogos em jogos.txt\n"); return 2; }
	auto colour = [&](int i) { return palettes[games[size_t(i)].id]; };
	Bar bar;
	bar.tabs = {"Jogar", "Biblioteca", "Sessões", "Ajustes"};
	bar.battery = 82;
	bar.clock = "21:40";

	// MARK: Home, in each situation
	Home v;
	HomeAnswer last;
	v.shelf = games;
	v.shelf[0].open = true;
	v.console = "PS5";
	auto drawHome = [&] { v.title = v.shelf[size_t(v.selected)].name; v.art = v.shelf[size_t(v.selected)].cover; HomeAnswer r = home(v, bar); if (r.kind) last = r; if (r.kind == HomeAnswer::Select) v.selected = r.index; };
	auto settle = [&](const ui::Palette &p, const std::function<void()> &d) { for (int i = 0; i < 40; i++) frameOf(p, d); };
	v.status = "Aberto no PS5 desde 21:05";
	v.primary = "Continuar jogando"; v.second = "Só controle"; v.secondIcon = ui::Icon::Pad;
	v.wire = ui::Wire::On; v.wireLabel = "5 GHz, 8,8 ms";
	settle(colour(0), drawHome);
	save("inicio-aberto");
	press(colour(0), drawHome, ImGuiKey_GamepadDpadDown);
	check(v.selected == 0, "descer dos botões cai no jogo escolhido");
	for (int i = 0; i < 3; i++) press(colour(0), drawHome, ImGuiKey_GamepadDpadRight);
	check(v.selected == 3, "andar na estante troca o jogo (escolhido: " + std::to_string(v.selected) + ")");
	v.status = "22 horas jogadas. O PS5 abre o jogo e o LANPlay já conecta."; v.primary = "Abrir e jogar"; v.second = "Só conectar"; v.secondIcon = ui::Icon::Globe; v.third = "Só controle"; v.thirdIcon = ui::Icon::Pad;
	settle(colour(3), drawHome);
	save("inicio-estante");
	last = {};
	press(colour(3), drawHome, ImGuiKey_GamepadFaceDown);
	check(last.kind == HomeAnswer::Launch && last.index == 3, "A na capa abre o jogo");
	press(colour(3), drawHome, ImGuiKey_GamepadDpadUp);
	last = {};
	press(colour(3), drawHome, ImGuiKey_GamepadFaceDown);
	check(last.kind == HomeAnswer::Primary || last.kind == HomeAnswer::Second || last.kind == HomeAnswer::Third, "subir volta para os botões");
	check(v.selected == 3, "subir não troca o jogo");
	press(colour(3), drawHome, ImGuiKey_GamepadDpadDown);
	check(v.selected == 3, "descer de novo volta ao mesmo jogo (escolhido: " + std::to_string(v.selected) + ")");
	for (int i = 0; i < 12; i++) press(colour(3), drawHome, ImGuiKey_GamepadDpadRight);
	last = {};
	press(colour(3), drawHome, ImGuiKey_GamepadFaceDown);
	check(last.kind == HomeAnswer::All, "o fim da estante é Ver tudo");
	v.selected = 1; v.shelf[0].open = false;
	v.status = "O PS5 está em repouso."; v.primary = "Acordar e jogar"; v.second = "Só acordar"; v.secondIcon = ui::Icon::Moon; v.third.clear(); v.wire = ui::Wire::Rest; v.wireLabel = "Pronto para acordar";
	v.notice = {"LANPlay 0.5.0 está pronto para instalar.", {"Atualizar agora", "Depois"}};
	settle(colour(1), drawHome);
	save("inicio-repouso-aviso");
	v.selected = 2; v.notice = {}; v.consoles = 2; v.status = "Você está em outra rede. O jogo vem pela internet, em 720p."; v.primary = "Jogar pela internet"; v.primaryIcon = ui::Icon::Globe; v.second.clear(); v.wire = ui::Wire::Away; v.wireLabel = "Pela internet";
	settle(colour(2), drawHome);
	save("inicio-fora");
	{
		Home empty;
		empty.title = "Vamos parear o seu PS5";
		empty.status = "No console: Configurações, Sistema, Uso remoto, Vincular dispositivo. É só uma vez.";
		empty.primary = "Parear o PS5"; empty.primaryIcon = ui::Icon::Plus; empty.console = "PS5"; empty.wireLabel = "Nenhum console ainda";
		settle(ui::Palette(), [&] { home(empty, bar); });
		save("inicio-vazio");
	}

	// MARK: Library
	{
		Library l;
		char search[64] = "";
		l.games = games; l.games[0].open = true; l.games[2].favorite = true;
		l.filters = {"Todos", "Favoritos", "Nunca abertos", "PS5", "PS4"};
		l.search = search; l.searchSize = sizeof(search);
		l.art = games[0].cover;
		bar.current = 1;
		LibraryAnswer a;
		int focus = -1;
		auto d = [&] { LibraryAnswer r = library(l, bar); if (r.kind) a = r; if (r.kind == LibraryAnswer::Focus) focus = r.index; };
		settle(colour(0), d);
		save("biblioteca");
		press(colour(0), d, ImGuiKey_GamepadDpadRight);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		settle(colour(0), d);
		save("biblioteca-desceu");
		check(focus > 6, "o controle anda na grade (jogo " + std::to_string(focus) + ")");
		a = {};
		press(colour(0), d, ImGuiKey_GamepadFaceLeft);
		check(a.kind == LibraryAnswer::Favorite && a.index == focus, "X marca o favorito");
		a = {};
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		check(a.kind == LibraryAnswer::Launch && a.index == focus, "A abre o jogo");
		for (int i = 0; i < 6; i++) press(colour(0), d, ImGuiKey_GamepadDpadUp);
		a = {};
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		check(a.kind == LibraryAnswer::Filter || ImGui::IsAnyItemActive(), "subir chega nos filtros");
		ImGui::ClearActiveID();
		frameOf(colour(0), d);
		a = {};
		press(colour(0), d, ImGuiKey_GamepadFaceRight);
		check(a.kind == LibraryAnswer::Back, "B volta");
	}
	// MARK: Sessions
	{
		Sessions s;
		s.title = "45 horas pelo Ally";
		s.totals = {{games[0].name, "16 horas", 16 / 29.f, games[0].cover}, {"Tela do PS5 e outros", "29 horas", 1, nullptr}};
		for (int i = 0; i < 14; i++) s.sessions.push_back({"14/12, 14:36", games[size_t(i % 3)].name + (i % 3 == 1 ? ", pela internet" : ""), "1 h 09 min", "9,1 ms", "3,6 ms"});
		s.art = games[0].cover;
		bar.current = 2;
		auto d = [&] { sessions(s, bar); };
		settle(colour(0), d);
		save("sessoes");
		for (int i = 0; i < 6; i++) press(colour(0), d, ImGuiKey_GamepadDpadDown);
		save("sessoes-desceu");
	}
	// MARK: Settings
	{
		int cat = 0, res = 1, fps = 1, rate = 2, sharp = 2;
		bool autoRate = true, vsync = false;
		bar.current = 3;
		auto d = [&] {
			cat = settingsBegin({"Imagem", "Som e vibração", "Controles", "Luzes e energia", "Painel do jogo", "Perfis", "Clipes", "Conta PSN", "Consoles", "LANPlay"}, cat, games[0].cover, bar);
			if (cat == 0) {
				ui::rowChoice("Resolução", res, {"720p", "1080p"}, "1080p usa toda a tela do Ally. 720p gasta menos rede e bateria.");
				ui::rowChoice("Quadros por segundo", fps, {"30", "60"}, "O PS5 manda no máximo 60. Para 120 na tela, ligue o AFMF da AMD.");
				ui::rowChoice("Taxa máxima", rate, {"10 Mbps", "15 Mbps", "20 Mbps", "30 Mbps"}, "O LANPlay começa pela taxa que a sua rede já aguentou e nunca passa daqui.");
				ui::rowToggle("Ajustar a taxa sozinho", autoRate, "Aprende quanto cada rede aguenta e baixa quando perde quadros.");
				ui::rowChoice("Nitidez", sharp, {"Desligada", "Leve", "Média", "Forte"}, "Desfaz o borrado da compressão, na placa de vídeo.");
				ui::rowToggle("Sincronia vertical", vsync, "Tira os cortes da imagem e soma alguns milissegundos de atraso.");
				ui::rowAction("Esquecer o que aprendeu", "20 Mbps", "Volta a começar pela taxa máxima.");
				ui::rowNote("A resolução e a taxa valem a partir da próxima conexão.");
			} else ui::rowNote("Outra categoria");
			settingsEnd();
		};
		settle(colour(0), d);
		save("ajustes");
		press(colour(0), d, ImGuiKey_GamepadDpadRight);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		check(cat == 0, "entrar nas opções não troca a categoria");
		press(colour(0), d, ImGuiKey_GamepadDpadRight);
		check(rate == 3, "direita aumenta a taxa (" + std::to_string(rate) + ")");
		settle(colour(0), d);
		save("ajustes-linha");
		for (int i = 0; i < 4; i++) press(colour(0), d, ImGuiKey_GamepadDpadLeft);
		check(cat == 0 && rate == 0, "no primeiro valor, esquerda volta às categorias (taxa " + std::to_string(rate) + ", categoria " + std::to_string(cat) + ")");
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		check(cat == 1, "descer nas categorias troca (" + std::to_string(cat) + ")");
		for (int i = 0; i < 8; i++) press(colour(0), d, ImGuiKey_GamepadDpadDown);
		check(cat == 9, "a última categoria é alcançada (" + std::to_string(cat) + ")");
		for (int i = 0; i < 9; i++) press(colour(0), d, ImGuiKey_GamepadDpadUp);
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		press(colour(0), d, ImGuiKey_GamepadDpadLeft);
		check(res == 0 && cat == 0, "A na categoria entra nas opções");
	}
	// MARK: Touch, and the settings opened at a category
	{
		int cat = 7, toggled = 0;
		bool on[16] = {}, back = false;
		float firstY = 0;
		auto d = [&] {
			cat = settingsBegin({"Imagem", "Som", "Controles", "Luzes", "Barra", "Perfis", "Clipes", "Conta PSN", "Consoles", "LANPlay"}, cat, games[0].cover, bar);
			firstY = ImGui::GetCursorScreenPos().y;
			for (int i = 0; i < 16; i++) if (ui::rowToggle(("Opção " + std::to_string(i + 1)).c_str(), on[i], "")) toggled++;
			if (settingsEnd()) back = true;
		};
		auto &io = ImGui::GetIO();
		auto finger = [&](float x, float y, int down) { // down: 1 press, 0 release, -1 just move
			io.AddMouseSourceEvent(ImGuiMouseSource_TouchScreen);
			io.AddMousePosEvent(ui::at(x, y).x, ui::at(x, y).y);
			if (down >= 0) io.AddMouseButtonEvent(0, down == 1);
			frameOf(colour(0), d);
			frameOf(colour(0), d);
		};
		settle(colour(0), d);
		check(cat == 7, "abre na categoria pedida (" + std::to_string(cat) + ")");
		cat = 2;
		settle(colour(0), d);
		check(cat == 2, "outra categoria pedida de fora vale (" + std::to_string(cat) + ")");
		float before = firstY;
		finger(700, 800, 1);
		for (int i = 1; i <= 8; i++) finger(700, 800 - 50.f * i, -1);
		finger(700, 400, 0);
		settle(colour(0), d);
		check(before - firstY > ui::U(300), "arrastar o dedo rola a lista");
		check(toggled == 0, "arrastar não aperta nada (" + std::to_string(toggled) + ")");
		float middle = (firstY - ui::at(0, 0).y) / ui::U(1) + 94 * 8 + 43; // the middle of a row
		finger(700, middle, 1);
		finger(700, middle, 0);
		check(toggled == 1, "um toque aperta (" + std::to_string(toggled) + ")");
		finger(215, ui::designHeight() - 30, 1);
		finger(215, ui::designHeight() - 30, 0);
		check(back, "tocar em B, Voltar, volta");
		io.AddMouseSourceEvent(ImGuiMouseSource_Mouse);
		io.AddMousePosEvent(-FLT_MAX, -FLT_MAX);
		frameOf(colour(0), d);
	}
	// MARK: Connecting, the menu, a message
	{
		Connecting c{games[0].name, "PS5", "Na rede de casa", "", {"Acordando o PS5", "Abrindo o jogo", "Conectando"}, 1, games[0].cover};
		settle(colour(0), [&] { connecting(c); });
		save("conectando");
		GameMenu m{games[0].name, "Jogando há 24 min, 82% de bateria", "8,8 ms", "3,6 ms", "20 Mbps", ui::Wire::On, "PS5", "5 GHz"};
		int answer = 0, rate = 2;
		auto d = [&] {
			SDL_FRect all{0, 0, float(w), float(h)};
			ImGui::GetBackgroundDrawList()->AddImage(ImTextureRef((ImTextureID)(intptr_t)games[0].cover), ImVec2(0, 0), ImVec2(all.w, all.h), ImVec2(0, 0.2f), ImVec2(1, 0.76f));
			gameMenuBegin(m);
			ui::rowAction("Botão PS", "View + B");
			ui::rowAction("Salvar os últimos 30 segundos", "View + RB");
			ui::rowAction("Capturar a tela", "View + LB");
			ui::rowChoice("Taxa máxima", rate, {"10 Mbps", "15 Mbps", "20 Mbps", "30 Mbps"});
			ui::rowAction("Perfil deste jogo");
			int r = gameMenuEnd();
			if (r) answer = r;
			toast("Clipe salvo em Vídeos");
		};
		settle(colour(0), d);
		save("menu-do-jogo");
		for (int i = 0; i < 9; i++) press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		check(answer == 2 || answer == 3, "descer até o fim chega em Sair (" + std::to_string(answer) + ")");
	}
	// MARK: Panels
	{
		char pin[16] = "", host[64] = "192.168.1.50", id[32] = "";
		int kind = 0, pressed = 0;
		bool back = false;
		auto d = [&] {
			ui::artIs("pair");
			ui::beginScreen("pairBack", games[0].cover, 0.12f);
			ImGui::End();
			panelBegin("pair", "Parear um console", "No console: Configurações, Sistema, Uso remoto, Vincular dispositivo. Digite aqui o código de 8 dígitos que ele mostra.");
			ui::rowInput("Código do console", pin, sizeof(pin), "", ImGuiInputTextFlags_CharsDecimal);
			ui::rowInput("Endereço do console", host, sizeof(host));
			ui::rowChoice("Tipo", kind, {"PS5", "PS4"});
			ui::rowInput("ID da conta PSN", id, sizeof(id));
			ImGui::Dummy(ImVec2(1, ui::U(8)));
			if (ui::button("doPair", "Parear", ui::Icon::None, true, 0, 82)) pressed = 1;
			ImGui::SameLine(0, ui::U(16));
			if (ui::button("cancelPair", "Voltar", ui::Icon::None, false, 0, 82)) pressed = 2;
			if (panelEnd()) back = true;
		};
		settle(colour(0), d);
		save("parear");
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadRight);
		check(kind == 1, "o controle chega no tipo e troca");
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadDown);
		press(colour(0), d, ImGuiKey_GamepadDpadRight);
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		check(pressed == 2, "chega nos botões do painel (" + std::to_string(pressed) + ")");
		for (int i = 0; i < 6; i++) press(colour(0), d, ImGuiKey_GamepadDpadUp);
		press(colour(0), d, ImGuiKey_GamepadFaceDown);
		ImGui::GetIO().AddInputCharactersUTF8("12345678");
		for (int i = 0; i < 4; i++) frameOf(colour(0), d);
		check(std::string(pin) == "12345678", std::string("A abre o texto e ele recebe o que se digita (") + pin + ")");
		save("parear-digitando");
		press(colour(0), d, ImGuiKey_GamepadFaceRight);
		check(!back, "B primeiro sai do texto");
		press(colour(0), d, ImGuiKey_GamepadFaceRight);
		check(back, "B de novo volta");
		int rate = 2, many[8] = {};
		auto profile = [&] {
			panelBegin("profile", "Perfil de " + games[0].name, "Vale sempre que este jogo estiver aberto. Imagem e taxa mudam ao reconectar.");
			ui::rowChoice("Taxa máxima", rate, {"Como no geral", "10 Mbps", "20 Mbps"});
			for (int i = 0; i < 6; i++) ui::rowChoice(("Opção " + std::to_string(i + 1)).c_str(), many[i], {"Como no geral", "Desligada", "Ligada"});
			ImGui::Dummy(ImVec2(1, ui::U(8)));
			ui::button("save", "Salvar", ui::Icon::None, true, 0, 82);
			panelEnd();
		};
		settle(colour(0), profile);
		save("perfil");
	}
	printf(failures ? "%d erro(s)\n" : "tudo certo\n", failures);
	return failures ? 1 : 0;
}
