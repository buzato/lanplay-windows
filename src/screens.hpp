#pragma once
// LANPlay's screens, drawn from plain data: main.cpp fills the views and acts on the answers, and
// tools/preview draws them with sample data on the Mac.
#include "ui.hpp"

namespace screens {

struct Game {
	std::string id, name, meta;            // meta: "33 horas, PS5"
	std::string imageURL;                  // where its cover comes from, when known
	SDL_Texture *cover = nullptr;
	bool open = false, favorite = false;
};

struct Notice { std::string text; std::vector<std::string> actions; };

// MARK: - Home

struct Home {
	std::string title, status;
	std::string primary, second, third;    // empty = no button
	ui::Icon primaryIcon = ui::Icon::Play, secondIcon = ui::Icon::None, thirdIcon = ui::Icon::None;
	bool busy = false;                     // waking: only "Cancelar"
	ui::Wire wire = ui::Wire::None;
	std::string console, wireLabel;
	std::vector<Game> shelf;
	int selected = 0;
	SDL_Texture *art = nullptr;
	Notice notice;
	int consoles = 1;
};
struct HomeAnswer {
	enum Kind { None, Primary, Second, Third, Select, Launch, All, NextConsole, Notice, Quit } kind = None;
	int index = 0;                         // the game, or the notice's action
};

struct Bar { std::vector<std::string> tabs; int current = 0, battery = -1; bool charging = false; std::string clock; int wanted = -1; };

HomeAnswer home(const Home &v, Bar &bar);

// MARK: - Library

struct Library {
	std::vector<Game> games;               // already filtered; covers come through `cover`
	std::vector<std::string> filters;
	int filter = 0;
	std::string message;                   // instead of the games
	std::string messageAction;
	SDL_Texture *art = nullptr;
	SDL_Texture *(*cover)(const Game &) = nullptr; // asked only for what is on screen
	char *search = nullptr;
	size_t searchSize = 0;
	bool loading = false;
};
struct LibraryAnswer {
	enum Kind { None, Filter, Launch, Favorite, Focus, Reload, MessageAction, Back } kind = None;
	int index = 0;
};
LibraryAnswer library(const Library &v, Bar &bar);

// MARK: - Sessions

struct Total { std::string name, time; float share = 0; SDL_Texture *cover = nullptr; };
struct Session { std::string when, game, length, network, screen; };
struct Sessions { std::string title; std::vector<Total> totals; std::vector<Session> sessions; SDL_Texture *art = nullptr; };
/// Returns true for "back".
bool sessions(const Sessions &v, Bar &bar);

// MARK: - Settings: categories at the left, rows in the middle (drawn by the caller), help at the right

/// Returns the category to show. Rows go between settingsBegin and settingsEnd.
int settingsBegin(const std::vector<std::string> &categories, int current, SDL_Texture *art, Bar &bar);
/// Returns true for "back".
bool settingsEnd();

// MARK: - Connecting and the menu over the game

struct Connecting {
	std::string title, console, wireLabel, detail;
	std::vector<std::string> steps;
	int step = 0;
	SDL_Texture *art = nullptr;
};
/// Returns true for "Cancelar".
bool connecting(const Connecting &v);

struct GameMenu {
	std::string title, status;
	std::string network, screen, picture;  // "8,8 ms"
	ui::Wire wire = ui::Wire::On;
	std::string console, wireLabel;
};
/// Opens the panel; rows (ui::rowAction…) go between begin and end. Answers: 1 continue, 2 leave, 3 leave and rest.
int gameMenuBegin(const GameMenu &v);
int gameMenuEnd();

/// A panel in the middle of the screen, over whatever is there: a title, a text and rows between begin and end.
void panelBegin(const char *name, const std::string &title, const std::string &text, float width = 1060);
/// Returns true for "back".
bool panelEnd();

/// The short message at the bottom.
void toast(const std::string &text, float bottom = 92);

} // namespace screens
