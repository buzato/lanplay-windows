// Test build only: its own data folder, so trying the screens never touches the LANPlay in use.
#pragma once
#ifdef __cplusplus
#include <SDL3/SDL.h>
static inline char *tourPrefPath(const char *org, const char *) { return SDL_GetPrefPath(org, "LANPlay-teste"); }
#define SDL_GetPrefPath tourPrefPath
#endif
