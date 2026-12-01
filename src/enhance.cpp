#include "enhance.hpp"

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>

#include <cmath>
#include <map>

namespace {

const char *kShaders = R"(
cbuffer Params : register(b0) {
	float2 srcSize;   // input texture, pixels
	float2 dstSize;   // output, pixels
	float sharpness;  // RCAS: 0 off … 1 strongest
	float3 pad;
};
Texture2D<float4> src : register(t0);

void vs(uint id : SV_VertexID, out float4 pos : SV_Position, out float2 uv : TEXCOORD0) {
	uv = float2((id << 1) & 2, id & 2);           // one triangle that covers the screen
	pos = float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float4 fetch(int2 p) { return src.Load(int3(clamp(p, int2(0, 0), int2(srcSize) - 1), 0)); }

// Lanczos-2: 4x4 taps around the source position.
float lanczos(float x) {
	x = abs(x);
	if (x < 1e-5) return 1;
	if (x >= 2) return 0;
	float px = 3.14159265 * x;
	return 2 * sin(px) * sin(px / 2) / (px * px);
}

float4 scale(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
	float2 p = pos.xy * (srcSize / dstSize) - 0.5;  // in source pixels
	int2 base = int2(floor(p));
	float2 f = p - base;
	float4 sum = 0;
	float wsum = 0;
	[unroll] for (int j = -1; j <= 2; j++) {
		float wy = lanczos(j - f.y);
		[unroll] for (int i = -1; i <= 2; i++) {
			float w = lanczos(i - f.x) * wy;
			sum += fetch(base + int2(i, j)) * w;
			wsum += w;
		}
	}
	return saturate(sum / wsum);
}

// RCAS (Robust Contrast-Adaptive Sharpening), AMD FidelityFX FSR 1, MIT license: sharpens only as
// much as the neighbourhood allows without clipping, so edges get crisp without halos.
float4 rcas(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target {
	int2 c = int2(pos.xy);
	float3 b = fetch(c + int2(0, -1)).rgb, d = fetch(c + int2(-1, 0)).rgb, e = fetch(c).rgb;
	float3 f = fetch(c + int2(1, 0)).rgb, h = fetch(c + int2(0, 1)).rgb;
	float3 mn4 = min(min(b, d), min(f, h)), mx4 = max(max(b, d), max(f, h));
	float3 hitMin = min(mn4, e) / (4.0 * mx4 + 1e-5);
	float3 hitMax = (1.0 - max(mx4, e)) / (4.0 * mn4 - 4.0 - 1e-5);
	float3 lobe3 = max(-hitMin, hitMax);
	float stops = 2.0 * (1.0 - sharpness);          // FSR's "stops": 0 is the strongest
	float lobe = max(-0.1875, min(max(lobe3.r, max(lobe3.g, lobe3.b)), 0.0)) * exp2(-stops);
	float3 color = (lobe * (b + d + f + h) + e) / (4.0 * lobe + 1.0);
	return float4(saturate(color), 1);
}
)";

struct Params { float srcW, srcH, dstW, dstH, sharpness, pad[3]; };

/// Everything the passes change, put back afterwards (SDL keeps its own idea of the state).
struct SavedState {
	ID3D11DeviceContext *ctx;
	UINT viewports = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE, scissors = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
	D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	D3D11_RECT sc[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE];
	ID3D11RasterizerState *rs = nullptr;
	ID3D11BlendState *blend = nullptr;
	FLOAT blendFactor[4];
	UINT sampleMask;
	ID3D11DepthStencilState *depth = nullptr;
	UINT stencilRef;
	ID3D11ShaderResourceView *psSrv = nullptr;
	ID3D11SamplerState *psSampler = nullptr;
	ID3D11PixelShader *ps = nullptr;
	ID3D11VertexShader *vs = nullptr;
	ID3D11GeometryShader *gs = nullptr;
	ID3D11Buffer *vsCb = nullptr, *psCb = nullptr;
	D3D11_PRIMITIVE_TOPOLOGY topology;
	ID3D11Buffer *ib = nullptr, *vb = nullptr;
	DXGI_FORMAT ibFormat;
	UINT ibOffset, vbStride, vbOffset;
	ID3D11InputLayout *layout = nullptr;
	ID3D11RenderTargetView *rtv = nullptr;
	ID3D11DepthStencilView *dsv = nullptr;

	explicit SavedState(ID3D11DeviceContext *c) : ctx(c) {
		ctx->RSGetViewports(&viewports, vp);
		ctx->RSGetScissorRects(&scissors, sc);
		ctx->RSGetState(&rs);
		ctx->OMGetBlendState(&blend, blendFactor, &sampleMask);
		ctx->OMGetDepthStencilState(&depth, &stencilRef);
		ctx->PSGetShaderResources(0, 1, &psSrv);
		ctx->PSGetSamplers(0, 1, &psSampler);
		ctx->PSGetShader(&ps, nullptr, nullptr);
		ctx->VSGetShader(&vs, nullptr, nullptr);
		ctx->GSGetShader(&gs, nullptr, nullptr);
		ctx->VSGetConstantBuffers(0, 1, &vsCb);
		ctx->PSGetConstantBuffers(0, 1, &psCb);
		ctx->IAGetPrimitiveTopology(&topology);
		ctx->IAGetIndexBuffer(&ib, &ibFormat, &ibOffset);
		ctx->IAGetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
		ctx->IAGetInputLayout(&layout);
		ctx->OMGetRenderTargets(1, &rtv, &dsv);
	}
	~SavedState() {
		ctx->RSSetViewports(viewports, vp);
		ctx->RSSetScissorRects(scissors, sc);
		ctx->RSSetState(rs);
		ctx->OMSetBlendState(blend, blendFactor, sampleMask);
		ctx->OMSetDepthStencilState(depth, stencilRef);
		ctx->PSSetShaderResources(0, 1, &psSrv);
		ctx->PSSetSamplers(0, 1, &psSampler);
		ctx->PSSetShader(ps, nullptr, 0);
		ctx->VSSetShader(vs, nullptr, 0);
		ctx->GSSetShader(gs, nullptr, 0);
		ctx->VSSetConstantBuffers(0, 1, &vsCb);
		ctx->PSSetConstantBuffers(0, 1, &psCb);
		ctx->IASetPrimitiveTopology(topology);
		ctx->IASetIndexBuffer(ib, ibFormat, ibOffset);
		ctx->IASetVertexBuffers(0, 1, &vb, &vbStride, &vbOffset);
		ctx->IASetInputLayout(layout);
		ctx->OMSetRenderTargets(1, &rtv, dsv);
		for (IUnknown *u : std::initializer_list<IUnknown *>{rs, blend, depth, psSrv, psSampler, ps, vs, gs, vsCb, psCb, ib, vb, layout, rtv, dsv})
			if (u) u->Release();
	}
};

} // namespace

struct Enhancer::Impl {
	ID3D11Device *device = nullptr;
	ID3D11DeviceContext *ctx = nullptr;
	ID3D11VertexShader *vs = nullptr;
	ID3D11PixelShader *scale = nullptr, *rcas = nullptr;
	ID3D11Buffer *params = nullptr;
	ID3D11RasterizerState *raster = nullptr;
	ID3D11BlendState *opaque = nullptr;
	std::map<ID3D11Texture2D *, ID3D11ShaderResourceView *> srvs;
	std::map<ID3D11Texture2D *, ID3D11RenderTargetView *> rtvs;

	void forget() {
		for (auto &v : srvs) v.second->Release();
		for (auto &v : rtvs) v.second->Release();
		srvs.clear();
		rtvs.clear();
	}
	~Impl() {
		forget();
		for (IUnknown *u : std::initializer_list<IUnknown *>{vs, scale, rcas, params, raster, opaque, ctx})
			if (u) u->Release();
	}
	ID3D11ShaderResourceView *srv(ID3D11Texture2D *t) {
		auto it = srvs.find(t);
		if (it != srvs.end()) return it->second;
		ID3D11ShaderResourceView *v = nullptr;
		if (FAILED(device->CreateShaderResourceView(t, nullptr, &v))) return nullptr;
		return srvs[t] = v;
	}
	ID3D11RenderTargetView *rtv(ID3D11Texture2D *t) {
		auto it = rtvs.find(t);
		if (it != rtvs.end()) return it->second;
		ID3D11RenderTargetView *v = nullptr;
		if (FAILED(device->CreateRenderTargetView(t, nullptr, &v))) return nullptr;
		return rtvs[t] = v;
	}
	/// One full-screen pass: `in` → `out` with `shader`.
	void pass(ID3D11PixelShader *shader, ID3D11Texture2D *in, ID3D11Texture2D *out, int inW, int inH, int w, int h, float sharp) {
		ID3D11ShaderResourceView *s = srv(in);
		ID3D11RenderTargetView *r = rtv(out);
		if (!s || !r) return;
		D3D11_MAPPED_SUBRESOURCE m;
		if (SUCCEEDED(ctx->Map(params, 0, D3D11_MAP_WRITE_DISCARD, 0, &m))) {
			Params p{float(inW), float(inH), float(w), float(h), sharp, {0, 0, 0}};
			memcpy(m.pData, &p, sizeof(p));
			ctx->Unmap(params, 0);
		}
		D3D11_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
		ctx->OMSetRenderTargets(1, &r, nullptr);
		ctx->RSSetViewports(1, &vp);
		ctx->RSSetState(raster);
		ctx->OMSetBlendState(opaque, nullptr, 0xffffffff);
		ctx->OMSetDepthStencilState(nullptr, 0);
		ctx->IASetInputLayout(nullptr);
		ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
		ctx->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
		ctx->VSSetShader(vs, nullptr, 0);
		ctx->GSSetShader(nullptr, nullptr, 0);
		ctx->PSSetShader(shader, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, &params);
		ctx->PSSetShaderResources(0, 1, &s);
		ctx->Draw(3, 0);
		ID3D11ShaderResourceView *none = nullptr;
		ctx->PSSetShaderResources(0, 1, &none); // `in` may be the next pass's target
	}
};

Enhancer::~Enhancer() {
	for (SDL_Texture *t : {source, scaled, output}) if (t) SDL_DestroyTexture(t);
	delete impl;
}

bool Enhancer::init(SDL_Renderer *r) {
	renderer = r;
	if (SDL_strcmp(SDL_GetRendererName(r), "direct3d11") != 0) return false;
	auto *device = (ID3D11Device *)SDL_GetPointerProperty(SDL_GetRendererProperties(r), SDL_PROP_RENDERER_D3D11_DEVICE_POINTER, nullptr);
	HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
	auto compile = compiler ? (pD3DCompile)(void *)GetProcAddress(compiler, "D3DCompile") : nullptr;
	if (!device || !compile) { SDL_Log("Melhorar imagem: sem D3D11 ou sem d3dcompiler_47"); return false; }
	impl = new Impl;
	impl->device = device;
	device->GetImmediateContext(&impl->ctx);
	auto build = [&](const char *entry, const char *target, ID3DBlob **out) {
		ID3DBlob *errors = nullptr;
		HRESULT hr = compile(kShaders, strlen(kShaders), "lanplay", nullptr, nullptr, entry, target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, out, &errors);
		if (FAILED(hr)) SDL_Log("Melhorar imagem: %s não compilou: %s", entry, errors ? (const char *)errors->GetBufferPointer() : "?");
		if (errors) errors->Release();
		return SUCCEEDED(hr);
	};
	ID3DBlob *vsBlob = nullptr, *scaleBlob = nullptr, *rcasBlob = nullptr;
	bool built = build("vs", "vs_4_0", &vsBlob) && build("scale", "ps_4_0", &scaleBlob) && build("rcas", "ps_4_0", &rcasBlob);
	if (built) {
		built = SUCCEEDED(device->CreateVertexShader(vsBlob->GetBufferPointer(), vsBlob->GetBufferSize(), nullptr, &impl->vs))
		     && SUCCEEDED(device->CreatePixelShader(scaleBlob->GetBufferPointer(), scaleBlob->GetBufferSize(), nullptr, &impl->scale))
		     && SUCCEEDED(device->CreatePixelShader(rcasBlob->GetBufferPointer(), rcasBlob->GetBufferSize(), nullptr, &impl->rcas));
	}
	for (ID3DBlob *b : {vsBlob, scaleBlob, rcasBlob}) if (b) b->Release();
	D3D11_BUFFER_DESC cb{sizeof(Params), D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
	D3D11_RASTERIZER_DESC rd{};
	rd.FillMode = D3D11_FILL_SOLID;
	rd.CullMode = D3D11_CULL_NONE;
	rd.DepthClipEnable = TRUE;
	D3D11_BLEND_DESC bd{};
	bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	built = built && SUCCEEDED(device->CreateBuffer(&cb, nullptr, &impl->params)) && SUCCEEDED(device->CreateRasterizerState(&rd, &impl->raster))
	        && SUCCEEDED(device->CreateBlendState(&bd, &impl->opaque));
	ok = built;
	SDL_Log("Melhorar imagem: %s", ok ? "Lanczos + RCAS prontos na GPU" : "indisponível");
	return ok;
}

static SDL_Texture *target(SDL_Renderer *r, SDL_Texture *t, int w, int h) {
	float tw = 0, th = 0;
	if (t) SDL_GetTextureSize(t, &tw, &th);
	if (t && int(tw) == w && int(th) == h) return t;
	if (t) SDL_DestroyTexture(t);
	SDL_Texture *n = SDL_CreateTexture(r, SDL_PIXELFORMAT_ABGR8888, SDL_TEXTUREACCESS_TARGET, w, h);
	if (n) SDL_SetTextureScaleMode(n, SDL_SCALEMODE_NEAREST);
	return n;
}

static ID3D11Texture2D *d3d(SDL_Texture *t) {
	return t ? (ID3D11Texture2D *)SDL_GetPointerProperty(SDL_GetTextureProperties(t), SDL_PROP_TEXTURE_D3D11_TEXTURE_POINTER, nullptr) : nullptr;
}

bool Enhancer::draw(SDL_Texture *video, const SDL_FRect &dst, float sharpness) {
	if (!ok || !video) return false;
	float vw, vh;
	SDL_GetTextureSize(video, &vw, &vh);
	int w = int(std::lround(dst.w)), h = int(std::lround(dst.h));
	if (w < 8 || h < 8) return false;
	bool scale = std::abs(w - vw) > 1 || std::abs(h - vh) > 1;
	if (!scale && sharpness <= 0.01f) return false; // nothing to do: the plain path is the same
	// Textures recreated on a size change: their views go too.
	if (int(vw) != srcW || int(vh) != srcH || w != outW || h != outH) {
		impl->forget();
		srcW = int(vw); srcH = int(vh); outW = w; outH = h;
	}
	source = target(renderer, source, srcW, srcH);
	output = target(renderer, output, outW, outH);
	if (scale) scaled = target(renderer, scaled, outW, outH);
	if (!source || !output || (scale && !scaled)) return false;

	// 1. The video (NV12, P010…) to RGB at its own size, by SDL.
	SDL_Texture *previous = SDL_GetRenderTarget(renderer);
	SDL_SetRenderTarget(renderer, source);
	SDL_RenderTexture(renderer, video, nullptr, nullptr);
	SDL_SetRenderTarget(renderer, previous);
	SDL_FlushRenderer(renderer); // SDL's queued work first, then ours
	// 2. Our passes.
	{
		SavedState keep(impl->ctx);
		if (scale) {
			impl->pass(impl->scale, d3d(source), d3d(scaled), srcW, srcH, outW, outH, 0);
			impl->pass(impl->rcas, d3d(scaled), d3d(output), outW, outH, outW, outH, sharpness);
		} else {
			impl->pass(impl->rcas, d3d(source), d3d(output), srcW, srcH, outW, outH, sharpness);
		}
	}
	// 3. The result, 1:1 on screen.
	SDL_FRect at{std::round(dst.x), std::round(dst.y), float(outW), float(outH)};
	SDL_RenderTexture(renderer, output, nullptr, &at);
	return true;
}
