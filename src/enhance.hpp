#pragma once
// Picture enhancement on the GPU, between the decoded frame and the screen: Lanczos-2 scaling
// (720p streams on the Ally's 1080p screen) and AMD's RCAS sharpening from FSR 1 (undoes the
// softness of video compression). Two pixel-shader passes on SDL's own D3D11 device, compiled at
// start with the d3dcompiler that ships with Windows; SDL's D3D11 state is saved and restored
// around them. If anything is missing it reports false and the plain path is used.
#include <SDL3/SDL.h>

class Enhancer {
public:
	~Enhancer();
	bool init(SDL_Renderer *renderer);
	bool ready() const { return ok; }
	/// Draws `video` (any SDL texture) at `dst` on the current render target, scaled with Lanczos when
	/// its size differs and sharpened with RCAS (`sharpness` 0…1). False: draw it the plain way.
	bool draw(SDL_Texture *video, const SDL_FRect &dst, float sharpness);

private:
	struct Impl;
	Impl *impl = nullptr;
	bool ok = false;
	SDL_Renderer *renderer = nullptr;
	SDL_Texture *source = nullptr, *scaled = nullptr, *output = nullptr; // RGBA render targets
	int srcW = 0, srcH = 0, outW = 0, outH = 0;
};
