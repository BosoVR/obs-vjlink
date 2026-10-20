/*
 * VJLink effect preview: renders every fullscreen effect without OBS.
 *
 * The .effect file goes through the same HLSL conversion as
 * tests/effect_shader_compile.test.ps1, the uniforms get what
 * effect_system.c binds (simulated 140 BPM kick/snare/hat track, metadata
 * defaults, metadata "reactions"), and prev_tex holds the last frame so
 * feedback effects build up like in OBS (RGBA8, blending off, black clear).
 *
 * Per effect it writes <id>.png: three frames side by side
 *   quiet (no music) | groove (between beats) | kick (right on a kick)
 * and one line of measurements to metrics.json.
 *
 * Usage: effect_preview <repo_root> <out_dir> [effect_id ...]
 */

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <wincodec.h>
#include <wrl/client.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <map>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

extern "C" {
#include "presets/cjson/cJSON.h"
}

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "oleaut32.lib")

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

/* Rendered at 720p (thin lasers/lines stay visible), saved at half size */
static const int W = 1280, H = 720;
static const int OW = W / 2, OH = H / 2;
static const float FPS = 60.0f;
static const float MUSIC_START = 2.0f;
static const float BPM = 140.0f;

static ComPtr<ID3D11Device> g_dev;
static ComPtr<ID3D11DeviceContext> g_ctx;

/* ---------------------------------------------------------------- audio */

struct Audio {
	float bands[4], bands_raw[4], bands_norm[4], chrono[4];
	float beat_phase, beat_pulse, bpm, beat_conf;
	float kick, snare, hat, onset, rms;
	float energy, brightness, trend, drop;
	float b14, b18, b116, b21, b41;
	int beat_count;
};

static float hash1(float x) { float s = sinf(x * 12.9898f) * 43758.5453f; return s - floorf(s); }

static Audio audio_at(float t, Audio *prev, float dt)
{
	Audio a = {};
	float T = 60.0f / BPM;
	if (t < MUSIC_START) {
		/* Silence with a bit of room noise; the beat gate holds the beat */
		for (int i = 0; i < 4; i++) {
			a.bands_norm[i] = 0.03f + 0.02f * hash1(t * 7.0f + i);
			a.bands[i] = a.bands_norm[i];
			a.bands_raw[i] = a.bands_norm[i] * 0.5f;
		}
		a.bpm = 0.0f; a.beat_conf = 0.0f; a.rms = 0.01f;
		a.energy = 0.05f; a.brightness = 0.3f;
	} else {
		float mt = t - MUSIC_START;
		a.beat_count = (int)floorf(mt / T);
		float p = mt / T - (float)a.beat_count;
		float sec = p * T;
		a.kick = expf(-sec * 23.0f);  /* audio_engine: 0.78 per 10.7 ms hop */
		a.snare = (a.beat_count & 1) ? 0.85f * expf(-sec * 31.0f) : 0.0f;
		a.hat = p >= 0.5f ? 0.8f * expf(-(p - 0.5f) * T * 40.0f) : 0.0f;
		a.beat_phase = p;
		a.beat_pulse = expf(-p * 5.0f);
		a.bpm = BPM; a.beat_conf = 0.9f;
		a.bands_norm[0] = std::min(1.0f, 0.28f + 0.72f * a.kick);
		a.bands_norm[1] = std::min(1.0f, 0.35f + 0.35f * a.snare + 0.08f * sinf(mt * 3.1f));
		a.bands_norm[2] = std::min(1.0f, 0.3f + 0.35f * a.snare + 0.25f * a.hat);
		a.bands_norm[3] = std::min(1.0f, 0.22f + 0.6f * a.hat);
		for (int i = 0; i < 4; i++) {
			a.bands[i] = a.bands_norm[i];
			a.bands_raw[i] = a.bands_norm[i] * 0.8f;
		}
		a.onset = std::max(a.kick, std::max(a.snare, a.hat * 0.6f));
		a.rms = 0.25f + 0.3f * a.kick;
		a.energy = 0.62f + 0.2f * a.kick;
		a.brightness = 0.45f + 0.2f * a.hat;
		a.b14 = p;
		a.b18 = p * 2.0f - floorf(p * 2.0f);
		a.b116 = p * 4.0f - floorf(p * 4.0f);
		a.b21 = ((float)(a.beat_count & 1) + p) * 0.5f;
		a.b41 = ((float)(a.beat_count & 3) + p) * 0.25f;
	}
	for (int i = 0; i < 4; i++) {
		float c = prev ? prev->chrono[i] : 0.0f;
		c += a.bands_norm[i] * dt * 0.5f;
		c -= c * dt * 0.05f;
		a.chrono[i] = std::min(c, 1.0f);
	}
	return a;
}

/* 512x4 RGBA32F, same layout as audio_engine.c */
static void fill_audio_texture(std::vector<float> &buf, const Audio &a,
                               std::vector<float> &history, float t)
{
	const int w = 512;
	std::fill(buf.begin(), buf.end(), 0.0f);
	for (int i = 0; i < w; i++) {
		float hz = i * 23.4375f;
		float m = 0.0f;
		if (hz < 234) m = a.bands_norm[0];
		else if (hz < 984) m = a.bands_norm[1] * 0.7f;
		else if (hz < 3984) m = a.bands_norm[2] * 0.5f;
		else m = a.bands_norm[3] * 0.35f;
		m *= 0.6f + 0.4f * hash1(i * 1.7f + floorf(t * 30.0f));
		m *= 1.0f / (1.0f + i * 0.01f);
		float *px = &buf[(0 * w + i) * 4];
		/* Real scale: |X| / (N/2), music bins around -60..-20 dB */
		px[0] = powf(10.0f, (-62.0f + 44.0f * std::min(1.0f, m * 1.6f)) / 20.0f); px[3] = 1.0f;
		float s = a.kick * sinf(i * 0.08f) * 0.8f +
		          (a.hat + a.snare * 0.5f) * (hash1(i + t * 100.0f) - 0.5f) * 0.6f +
		          a.bands_norm[1] * 0.2f * sinf(i * 0.37f + t * 10.0f);
		px = &buf[(1 * w + i) * 4];
		px[0] = s; px[3] = 1.0f;
	}
	for (int i = 0; i < 4; i++) {
		float *px = &buf[(2 * w + i) * 4];
		px[0] = a.bands_norm[i]; px[1] = std::min(1.0f, a.bands_norm[i] * 1.1f); px[3] = 1.0f;
		px = &buf[(2 * w + 4 + i) * 4];
		px[0] = a.chrono[i]; px[1] = a.bands_raw[i]; px[2] = a.onset; px[3] = 1.0f;
	}
	float *px = &buf[(2 * w + 8) * 4];
	px[0] = a.beat_phase; px[1] = a.bpm / 300.0f; px[2] = a.beat_conf; px[3] = a.rms;
	px = &buf[(2 * w + 9) * 4];
	px[0] = a.beat_pulse; px[1] = a.energy; px[2] = a.brightness; px[3] = a.drop;
	px = &buf[(2 * w + 10) * 4];
	for (int i = 0; i < 4; i++) px[i] = a.bands_norm[i];
	px = &buf[(2 * w + 11) * 4];
	px[0] = a.trend * 0.5f + 0.5f; px[1] = a.kick; px[2] = a.snare; px[3] = a.hat;
	/* history scrolls: newest at the end */
	history.erase(history.begin(), history.begin() + 4);
	for (int i = 0; i < 4; i++) history.push_back(a.bands_norm[i]);
	for (int i = 0; i < w; i++)
		for (int c = 0; c < 4; c++) buf[(3 * w + i) * 4 + c] = history[i * 4 + c];
}

/* --------------------------------------------------------------- shader */

struct SamplerDef { std::string name; D3D11_FILTER filter; D3D11_TEXTURE_ADDRESS_MODE u, v; };

static D3D11_TEXTURE_ADDRESS_MODE parse_address(const std::string &s)
{
	std::string l = s; std::transform(l.begin(), l.end(), l.begin(), ::tolower);
	if (l.find("wrap") != std::string::npos || l.find("repeat") != std::string::npos) return D3D11_TEXTURE_ADDRESS_WRAP;
	if (l.find("mirror") != std::string::npos) return D3D11_TEXTURE_ADDRESS_MIRROR;
	if (l.find("border") != std::string::npos) return D3D11_TEXTURE_ADDRESS_BORDER;
	return D3D11_TEXTURE_ADDRESS_CLAMP;
}

static std::string read_text(const fs::path &p)
{
	std::ifstream f(p, std::ios::binary);
	std::stringstream ss; ss << f.rdbuf();
	std::string s = ss.str();
	if (s.size() >= 3 && (unsigned char)s[0] == 0xEF) s = s.substr(3);
	return s;
}

struct Var { UINT offset, size; D3D_SHADER_VARIABLE_TYPE type; UINT cols, rows; };

struct Effect {
	std::string id;
	ComPtr<ID3D11PixelShader> ps;
	ComPtr<ID3D11VertexShader> vs;
	ComPtr<ID3D11Buffer> cb;
	std::vector<unsigned char> cbdata;
	std::map<std::string, Var> vars;
	std::map<std::string, UINT> tex_slots;
	std::vector<std::pair<UINT, SamplerDef>> samplers;
	std::string error;
};

static bool compile(const std::string &src, const char *entry, const char *target,
                    ComPtr<ID3DBlob> &out, std::string &err)
{
	ComPtr<ID3DBlob> errors;
	HRESULT hr = D3DCompile(src.data(), src.size(), "effect", nullptr, nullptr, entry,
	                        target, D3DCOMPILE_OPTIMIZATION_LEVEL1, 0, &out, &errors);
	if (FAILED(hr)) {
		err = errors ? std::string((char *)errors->GetBufferPointer(), errors->GetBufferSize()) : "compile failed";
		return false;
	}
	return true;
}

static bool load_effect(const fs::path &path, Effect &e)
{
	std::string src = read_text(path);
	size_t tech = src.find("technique Draw");
	if (tech == std::string::npos) { e.error = "no Draw technique"; return false; }
	std::smatch m;
	std::string techs = src.substr(tech);
	if (!std::regex_search(techs, m, std::regex(R"(pixel_shader\s*=\s*(\w+)\s*\()"))) { e.error = "no pixel shader"; return false; }
	std::string entry = m[1];
	std::string hlsl = src.substr(0, tech);

	std::vector<SamplerDef> sdefs;
	std::regex samp_re(R"(sampler_state\s+(\w+)\s*\{([^}]+)\};)");
	for (auto it = std::sregex_iterator(hlsl.begin(), hlsl.end(), samp_re); it != std::sregex_iterator(); ++it) {
		SamplerDef d; d.name = (*it)[1];
		std::string body = (*it)[2];
		std::smatch f;
		d.filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
		if (std::regex_search(body, f, std::regex(R"(Filter\s*=\s*(\w+))")) &&
		    f[1].str().find("Point") != std::string::npos)
			d.filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
		d.u = d.v = D3D11_TEXTURE_ADDRESS_CLAMP;
		if (std::regex_search(body, f, std::regex(R"(AddressU\s*=\s*(\w+))"))) d.u = parse_address(f[1]);
		if (std::regex_search(body, f, std::regex(R"(AddressV\s*=\s*(\w+))"))) d.v = parse_address(f[1]);
		sdefs.push_back(d);
	}

	hlsl = std::regex_replace(hlsl, std::regex(R"((^|\n)uniform\s+texture2d\s+(\w+)\s*;)"), "$1Texture2D $2;");
	hlsl = std::regex_replace(hlsl, std::regex(R"((^|\n)(uniform\s+float(?:\d(?:x\d)?)?\s+\w+)\s*=\s*[^;]+;)"), "$1$2;");
	hlsl = std::regex_replace(hlsl, std::regex(R"((^|\n)uniform\s+)"), "$1");
	hlsl = std::regex_replace(hlsl, samp_re, "SamplerState $1;");
	auto replace_all = [&](const std::string &a, const std::string &b) {
		for (size_t p = 0; (p = hlsl.find(a, p)) != std::string::npos; p += b.size()) hlsl.replace(p, a.size(), b);
	};
	replace_all(": TARGET", ": SV_Target");
	replace_all(": POSITION", ": SV_Position");

	ComPtr<ID3DBlob> psb;
	if (!compile(hlsl, entry.c_str(), "ps_5_0", psb, e.error)) return false;
	if (FAILED(g_dev->CreatePixelShader(psb->GetBufferPointer(), psb->GetBufferSize(), nullptr, &e.ps))) { e.error = "CreatePixelShader"; return false; }

	ComPtr<ID3D11ShaderReflection> refl;
	D3DReflect(psb->GetBufferPointer(), psb->GetBufferSize(), IID_PPV_ARGS(&refl));
	D3D11_SHADER_DESC sd; refl->GetDesc(&sd);

	/* Vertex shader that feeds exactly the pixel shader's inputs */
	std::string vs = "struct O {";
	std::string body;
	for (UINT i = 0; i < sd.InputParameters; i++) {
		D3D11_SIGNATURE_PARAMETER_DESC pd; refl->GetInputParameterDesc(i, &pd);
		int comps = (pd.Mask & 8) ? 4 : (pd.Mask & 4) ? 3 : (pd.Mask & 2) ? 2 : 1;
		std::string sem = pd.SemanticName; if (pd.SemanticIndex) sem += std::to_string(pd.SemanticIndex);
		std::string name = "v" + std::to_string(i);
		std::string ty = comps == 1 ? "float" : "float" + std::to_string(comps);
		vs += ty + " " + name + " : " + sem + ";";
		std::string upper = pd.SemanticName; std::transform(upper.begin(), upper.end(), upper.begin(), ::toupper);
		if (upper == "SV_POSITION") body += "o." + name + " = float4(p, 0, 1);";
		else {
			std::string uv4 = "float4(uv, 0, 1)";
			body += "o." + name + " = (" + ty + ")" + (comps == 1 ? "uv.x" : comps == 2 ? "uv" : comps == 3 ? "float3(uv,0)" : uv4) + ";";
		}
	}
	vs += "}; O main(uint id : SV_VertexID) { float2 uv = float2((id << 1) & 2, id & 2); float2 p = uv * float2(2, -2) + float2(-1, 1); O o; " + body + " return o; }";
	ComPtr<ID3DBlob> vsb;
	if (!compile(vs, "main", "vs_5_0", vsb, e.error)) { e.error = "VS: " + e.error; return false; }
	g_dev->CreateVertexShader(vsb->GetBufferPointer(), vsb->GetBufferSize(), nullptr, &e.vs);

	for (UINT i = 0; i < sd.BoundResources; i++) {
		D3D11_SHADER_INPUT_BIND_DESC bd; refl->GetResourceBindingDesc(i, &bd);
		if (getenv("FXDEBUG")) printf("  bind %s type %d slot %u\n", bd.Name, (int)bd.Type, bd.BindPoint);
		if (bd.Type == D3D_SIT_TEXTURE) e.tex_slots[bd.Name] = bd.BindPoint;
		if (bd.Type == D3D_SIT_SAMPLER) {
			SamplerDef d{bd.Name, D3D11_FILTER_MIN_MAG_MIP_LINEAR, D3D11_TEXTURE_ADDRESS_CLAMP, D3D11_TEXTURE_ADDRESS_CLAMP};
			for (auto &s : sdefs) if (s.name == bd.Name) d = s;
			e.samplers.push_back({bd.BindPoint, d});
		}
	}
	ID3D11ShaderReflectionConstantBuffer *cb = refl->GetConstantBufferByName("$Globals");
	D3D11_SHADER_BUFFER_DESC cbd;
	if (cb && SUCCEEDED(cb->GetDesc(&cbd))) {
		e.cbdata.assign((cbd.Size + 15) & ~15u, 0);
		for (UINT i = 0; i < cbd.Variables; i++) {
			auto *v = cb->GetVariableByIndex(i);
			D3D11_SHADER_VARIABLE_DESC vd; v->GetDesc(&vd);
			D3D11_SHADER_TYPE_DESC td; v->GetType()->GetDesc(&td);
			e.vars[vd.Name] = {vd.StartOffset, vd.Size, td.Type, td.Columns, td.Rows};
			if (getenv("FXDEBUG")) printf("  var %s off %u size %u type %d\n", vd.Name, vd.StartOffset, vd.Size, (int)td.Type);
		}
		D3D11_BUFFER_DESC bdesc = {};
		bdesc.ByteWidth = (UINT)e.cbdata.size();
		bdesc.Usage = D3D11_USAGE_DEFAULT;
		bdesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		g_dev->CreateBuffer(&bdesc, nullptr, &e.cb);
	}
	return true;
}

static void set_floats(Effect &e, const std::string &name, const float *v, int n)
{
	auto it = e.vars.find(name);
	if (it == e.vars.end()) return;
	const Var &var = it->second;
	unsigned char *dst = e.cbdata.data() + var.offset;
	int count = std::min<int>(n, var.size / 4);
	for (int i = 0; i < count; i++) {
		if (var.type == D3D_SVT_INT || var.type == D3D_SVT_UINT) { int x = (int)v[i]; memcpy(dst + i * 4, &x, 4); }
		else if (var.type == D3D_SVT_BOOL) { int x = v[i] != 0.0f; memcpy(dst + i * 4, &x, 4); }
		else memcpy(dst + i * 4, &v[i], 4);
	}
}
static void set1(Effect &e, const char *n, float v) { set_floats(e, n, &v, 1); }
static void set4(Effect &e, const char *n, const float *v) { set_floats(e, n, v, 4); }

/* -------------------------------------------------------------- metadata */

struct Param { std::string name; float def[4], mn, mx; };
struct Reaction { int param; std::string on; float amount; int curve; float smoothing; float state; };
struct Meta { std::vector<Param> params; std::vector<Reaction> reactions; int drive = -1; bool requires_input = false; std::string role; };

static Meta load_meta(const fs::path &root, const std::string &id)
{
	Meta m;
	fs::path p;
	for (auto &de : fs::recursive_directory_iterator(root / "effects_meta"))
		if (de.path().filename() == id + ".json") p = de.path();
	if (p.empty()) return m;
	std::string text = read_text(p);
	cJSON *j = cJSON_Parse(text.c_str());
	if (!j) return m;
	cJSON *ri = cJSON_GetObjectItem(j, "requires_input");
	m.requires_input = cJSON_IsTrue(ri);
	cJSON *role = cJSON_GetObjectItem(j, "role");
	if (cJSON_IsString(role)) m.role = role->valuestring;
	cJSON *ps = cJSON_GetObjectItem(j, "params"), *x;
	cJSON_ArrayForEach(x, ps) {
		cJSON *id_ = cJSON_GetObjectItem(x, "id"), *nm = cJSON_GetObjectItem(x, "name");
		Param q = {};
		q.name = cJSON_IsString(id_) ? id_->valuestring : cJSON_IsString(nm) ? nm->valuestring : "";
		cJSON *d = cJSON_GetObjectItem(x, "default");
		if (cJSON_IsNumber(d)) q.def[0] = (float)d->valuedouble;
		else if (cJSON_IsArray(d)) for (int i = 0; i < 4 && i < cJSON_GetArraySize(d); i++) q.def[i] = (float)cJSON_GetArrayItem(d, i)->valuedouble;
		cJSON *mn = cJSON_GetObjectItem(x, "min"), *mx = cJSON_GetObjectItem(x, "max");
		q.mn = cJSON_IsNumber(mn) ? (float)mn->valuedouble : 0.0f;
		q.mx = cJSON_IsNumber(mx) ? (float)mx->valuedouble : 1.0f;
		m.params.push_back(q);
	}
	auto find = [&](const char *n) { for (size_t i = 0; i < m.params.size(); i++) if (m.params[i].name == n) return (int)i; return -1; };
	m.drive = find("audio_drive"); if (m.drive < 0) m.drive = find("audio_react"); if (m.drive < 0) m.drive = find("audio_reactivity");
	cJSON *rs = cJSON_GetObjectItem(j, "reactions");
	cJSON_ArrayForEach(x, rs) {
		cJSON *on = cJSON_GetObjectItem(x, "on"), *pa = cJSON_GetObjectItem(x, "param");
		if (!cJSON_IsString(on) || !cJSON_IsString(pa)) continue;
		int pi = find(pa->valuestring);
		if (pi < 0) continue;
		Reaction r = {pi, on->valuestring, 0.25f, 0, 0.0f, 0.0f};
		cJSON *am = cJSON_GetObjectItem(x, "amount"); if (cJSON_IsNumber(am)) r.amount = (float)am->valuedouble;
		cJSON *cu = cJSON_GetObjectItem(x, "curve");
		if (cJSON_IsString(cu)) { std::string c = cu->valuestring; r.curve = c == "punch" ? 1 : c == "soft" ? 2 : c == "gate" ? 3 : c == "stomp" ? 4 : 0; }
		cJSON *sm = cJSON_GetObjectItem(x, "smoothing"); if (cJSON_IsNumber(sm)) r.smoothing = (float)sm->valuedouble;
		m.reactions.push_back(r);
	}
	cJSON_Delete(j);
	return m;
}

static float react_source(const std::string &s, const Audio &a)
{
	if (s == "kick") return a.kick; if (s == "snare") return a.snare; if (s == "hat") return a.hat;
	if (s == "beat") return a.beat_pulse; if (s == "drop") return a.drop; if (s == "energy") return a.energy;
	if (s == "brightness") return a.brightness; if (s == "build") return std::max(0.0f, a.trend);
	if (s == "bass") return a.bands_norm[0]; if (s == "mid") return (a.bands_norm[1] + a.bands_norm[2]) * 0.5f;
	if (s == "treble") return a.bands_norm[3]; if (s == "onset") return a.onset;
	if (s == "lowmid") return a.bands_norm[1]; if (s == "highmid") return a.bands_norm[2];
	if (s == "level") return a.rms;
	return 0.0f;
}

/* -------------------------------------------------------------- textures */

struct Tex { ComPtr<ID3D11Texture2D> t; ComPtr<ID3D11ShaderResourceView> srv; ComPtr<ID3D11RenderTargetView> rtv; };

static Tex make_tex(int w, int h, DXGI_FORMAT fmt, const void *data, int pitch, bool rt, bool dynamic = false)
{
	Tex t;
	D3D11_TEXTURE2D_DESC d = {};
	d.Width = w; d.Height = h; d.MipLevels = 1; d.ArraySize = 1; d.Format = fmt;
	d.SampleDesc.Count = 1;
	d.Usage = dynamic ? D3D11_USAGE_DYNAMIC : D3D11_USAGE_DEFAULT;
	d.CPUAccessFlags = dynamic ? D3D11_CPU_ACCESS_WRITE : 0;
	d.BindFlags = D3D11_BIND_SHADER_RESOURCE | (rt ? D3D11_BIND_RENDER_TARGET : 0);
	D3D11_SUBRESOURCE_DATA s = {data, (UINT)pitch, 0};
	g_dev->CreateTexture2D(&d, data ? &s : nullptr, &t.t);
	g_dev->CreateShaderResourceView(t.t.Get(), nullptr, &t.srv);
	if (rt) g_dev->CreateRenderTargetView(t.t.Get(), nullptr, &t.rtv);
	return t;
}

/* A stage-photo stand-in for filters: sky gradient, crowd silhouettes,
 * light beams, a bright logo plate and fine detail lines. */
static std::vector<uint32_t> test_image(int w, int h)
{
	std::vector<uint32_t> px(w * h);
	for (int y = 0; y < h; y++) for (int x = 0; x < w; x++) {
		float u = x / (float)w, v = y / (float)h;
		float r = 0.08f + 0.35f * (1 - v), g = 0.05f + 0.15f * (1 - v), b = 0.2f + 0.5f * (1 - v);
		for (int k = 0; k < 5; k++) {
			float cx = 0.15f + k * 0.175f;
			float d = fabsf((u - cx) - (v - 0.0f) * (k - 2) * 0.12f);
			float beam = expf(-d * 40.0f) * (1 - v);
			r += beam * (k % 2 ? 0.9f : 0.2f); g += beam * 0.3f; b += beam * (k % 2 ? 0.3f : 1.0f);
		}
		float dx = u - 0.5f, dy = v - 0.42f;
		if (fabsf(dx) < 0.16f && fabsf(dy) < 0.09f) {
			bool letter = (fmodf((u - 0.34f) * 40.0f, 3.0f) < 1.5f) && fabsf(dy) < 0.05f;
			r = letter ? 1.0f : 0.1f; g = letter ? 0.95f : 0.1f; b = letter ? 0.85f : 0.12f;
		}
		float crowd = 0.78f + 0.04f * sinf(u * 90.0f) + 0.03f * sinf(u * 37.0f + 1.0f);
		if (v > crowd) { r = g = b = 0.02f; }
		if (((x / 8) + (y / 8)) % 2 == 0 && v > 0.93f) { r += 0.1f; g += 0.1f; b += 0.1f; }
		auto c8 = [](float f) { return (uint32_t)(std::min(1.0f, std::max(0.0f, f)) * 255.0f + 0.5f); };
		px[y * w + x] = c8(r) | (c8(g) << 8) | (c8(b) << 16) | 0xFF000000u;
	}
	return px;
}

/* White "VJ" style logo on transparent: ring + bars */
static std::vector<uint32_t> test_logo(int s)
{
	std::vector<uint32_t> px(s * s);
	for (int y = 0; y < s; y++) for (int x = 0; x < s; x++) {
		float u = x / (float)s - 0.5f, v = y / (float)s - 0.5f;
		float r = sqrtf(u * u + v * v);
		bool on = (r > 0.36f && r < 0.46f) || (fabsf(u) < 0.06f && fabsf(v) < 0.3f) ||
		          (fabsf(v) < 0.06f && fabsf(u) < 0.25f);
		px[y * s + x] = on ? 0xFFFFFFFFu : 0x00000000u;
	}
	return px;
}

static bool save_png(const wchar_t *path, const std::vector<uint32_t> &rgba, int w, int h)
{
	ComPtr<IWICImagingFactory> f;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
	ComPtr<IWICStream> st; f->CreateStream(&st);
	if (FAILED(st->InitializeFromFilename(path, GENERIC_WRITE))) return false;
	ComPtr<IWICBitmapEncoder> enc; f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &enc);
	enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
	ComPtr<IWICBitmapFrameEncode> fr; enc->CreateNewFrame(&fr, nullptr);
	fr->Initialize(nullptr); fr->SetSize(w, h);
	/* The PNG encoder may answer with BGRA instead of the asked RGBA */
	WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppRGBA; fr->SetPixelFormat(&fmt);
	std::vector<uint32_t> px = rgba;
	if (IsEqualGUID(fmt, GUID_WICPixelFormat32bppBGRA))
		for (auto &p : px) p = (p & 0xFF00FF00u) | ((p & 255u) << 16) | ((p >> 16) & 255u);
	fr->WritePixels(h, w * 4, (UINT)(px.size() * 4), (BYTE *)px.data());
	fr->Commit(); enc->Commit();
	return true;
}

static bool save_jpg(const wchar_t *path, const std::vector<uint32_t> &rgba, int w, int h)
{
	std::vector<BYTE> bgr((size_t)w * h * 3);
	for (size_t i = 0; i < (size_t)w * h; i++) {
		bgr[i * 3 + 0] = (BYTE)((rgba[i] >> 16) & 255);
		bgr[i * 3 + 1] = (BYTE)((rgba[i] >> 8) & 255);
		bgr[i * 3 + 2] = (BYTE)(rgba[i] & 255);
	}
	ComPtr<IWICImagingFactory> f;
	if (FAILED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f)))) return false;
	ComPtr<IWICStream> st; f->CreateStream(&st);
	if (FAILED(st->InitializeFromFilename(path, GENERIC_WRITE))) return false;
	ComPtr<IWICBitmapEncoder> enc; f->CreateEncoder(GUID_ContainerFormatJpeg, nullptr, &enc);
	enc->Initialize(st.Get(), WICBitmapEncoderNoCache);
	ComPtr<IWICBitmapFrameEncode> fr; ComPtr<IPropertyBag2> props;
	enc->CreateNewFrame(&fr, &props);
	PROPBAG2 opt = {}; opt.pstrName = (LPOLESTR)L"ImageQuality";
	VARIANT v; VariantInit(&v); v.vt = VT_R4; v.fltVal = 0.82f;
	props->Write(1, &opt, &v);
	fr->Initialize(props.Get()); fr->SetSize(w, h);
	WICPixelFormatGUID fmt = GUID_WICPixelFormat24bppBGR; fr->SetPixelFormat(&fmt);
	fr->WritePixels(h, w * 3, (UINT)bgr.size(), bgr.data());
	fr->Commit(); enc->Commit();
	return true;
}

/* ------------------------------------------------------------------ main */

struct Frame { std::vector<uint32_t> px; };

static std::vector<uint32_t> read_back(ID3D11Texture2D *src, const std::vector<uint32_t> *bg)
{
	D3D11_TEXTURE2D_DESC d; src->GetDesc(&d);
	d.Usage = D3D11_USAGE_STAGING; d.BindFlags = 0; d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
	ComPtr<ID3D11Texture2D> st; g_dev->CreateTexture2D(&d, nullptr, &st);
	g_ctx->CopyResource(st.Get(), src);
	D3D11_MAPPED_SUBRESOURCE m; g_ctx->Map(st.Get(), 0, D3D11_MAP_READ, 0, &m);
	std::vector<uint32_t> out(W * H);
	for (int y = 0; y < H; y++) memcpy(&out[y * W], (char *)m.pData + y * m.RowPitch, W * 4);
	g_ctx->Unmap(st.Get(), 0);
	/* The compositor source draws opaque (alpha ignored, transparent_bg
	 * off by default); overlays are blended over the picture below
	 * with their alpha like band FX in "Normal" mode */
	for (size_t i = 0; i < out.size(); i++) {
		if (!bg) { out[i] |= 0xFF000000u; continue; }
		uint32_t p = out[i], a = p >> 24, q = (*bg)[i];
		auto mix = [&](int sh) { return (((p >> sh) & 255) * a + ((q >> sh) & 255) * (255 - a)) / 255; };
		out[i] = mix(0) | (mix(8) << 8) | (mix(16) << 16) | 0xFF000000u;
	}
	return out;
}

static std::vector<uint32_t> downsample2(const std::vector<uint32_t> &src, int w, int h)
{
	std::vector<uint32_t> out((w / 2) * (h / 2));
	for (int y = 0; y < h / 2; y++) for (int x = 0; x < w / 2; x++) {
		uint32_t acc[3] = {};
		for (int k = 0; k < 4; k++) {
			uint32_t p = src[(y * 2 + k / 2) * w + x * 2 + (k & 1)];
			acc[0] += p & 255; acc[1] += (p >> 8) & 255; acc[2] += (p >> 16) & 255;
		}
		out[y * (w / 2) + x] = (acc[0] / 4) | ((acc[1] / 4) << 8) | ((acc[2] / 4) << 16) | 0xFF000000u;
	}
	return out;
}

static float luma(uint32_t p) { return (0.2126f * (p & 255) + 0.7152f * ((p >> 8) & 255) + 0.0722f * ((p >> 16) & 255)) / 255.0f; }

int main(int argc, char **argv)
{
	if (argc < 3) { fprintf(stderr, "usage: effect_preview <repo_root> <out_dir> [ids]\n"); return 2; }
	fs::path root = argv[1], out = argv[2];
	fs::create_directories(out);
	std::vector<std::string> only(argv + 3, argv + argc);
	CoInitializeEx(nullptr, COINIT_MULTITHREADED);

	D3D_FEATURE_LEVEL fl = D3D_FEATURE_LEVEL_11_0;
	if (FAILED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, &fl, 1, D3D11_SDK_VERSION, &g_dev, nullptr, &g_ctx))) {
		fprintf(stderr, "no D3D11 device\n"); return 1;
	}

	auto img = test_image(W, H);
	Tex image = make_tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, img.data(), W * 4, false);
	auto logo = test_logo(256);
	Tex logo_tex = make_tex(256, 256, DXGI_FORMAT_R8G8B8A8_UNORM, logo.data(), 256 * 4, false);
	uint32_t black = 0xFF000000u;
	Tex fallback = make_tex(1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, &black, 4, false);
	Tex audio = make_tex(512, 4, DXGI_FORMAT_R32G32B32A32_FLOAT, nullptr, 0, false, true);
	Tex rt[2] = {make_tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0, true), make_tex(W, H, DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, 0, true)};

	std::vector<fs::path> files;
	for (auto &de : fs::recursive_directory_iterator(root / "effects"))
		if (de.path().extension() == ".effect") files.push_back(de.path());
	std::sort(files.begin(), files.end());

	const float T = 60.0f / BPM;
	/* capture moments: quiet, groove (between beats), right on a kick */
	const float t_quiet = MUSIC_START - 0.1f;
	const float t_groove = MUSIC_START + 9.6f * T;
	/* kick + snare; FX_KICK_OFFSET_MS looks later into the hit */
	const float kick_offset = getenv("FX_KICK_OFFSET_MS") ? (float)atof(getenv("FX_KICK_OFFSET_MS")) / 1000.0f : 0.0f;
	const float t_kick = MUSIC_START + 13.0f * T + 0.5f / FPS + kick_offset;
	const int frames = (int)ceilf((t_kick + 0.02f) * FPS);

	std::ofstream metrics(out / "metrics.json");
	metrics << "[\n";
	bool first = true;
	/* half-size strips for contact sheets (6 effects per sheet) */
	std::vector<std::pair<std::string, std::vector<uint32_t>>> thumbs;

	for (auto &f : files) {
		std::string id = f.stem().string();
		std::string cat = f.parent_path().filename().string();
		if (!only.empty() && std::find(only.begin(), only.end(), id) == only.end()) continue;
		if (cat == "common" || id == "particle_sim" || id == "particle_render") continue;

		Effect e; e.id = id;
		Meta meta = load_meta(root, id);
		/* Filters, overlays and post effects work on the layer below;
		 * show them on the test picture */
		const bool feeds_input = meta.requires_input || (!meta.role.empty() && meta.role != "generator");
		bool ok = load_effect(f, e);
		if (!ok) {
			fprintf(stderr, "%s: %s\n", id.c_str(), e.error.substr(0, 300).c_str());
			metrics << (first ? "" : ",\n") << "{\"id\":\"" << id << "\",\"error\":true}";
			first = false;
			continue;
		}

		std::vector<SamplerDef> sdef;
		std::vector<ComPtr<ID3D11SamplerState>> samplers;
		for (auto &s : e.samplers) {
			D3D11_SAMPLER_DESC d = {};
			d.Filter = s.second.filter; d.AddressU = s.second.u; d.AddressV = s.second.v; d.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
			d.MaxLOD = D3D11_FLOAT32_MAX; d.ComparisonFunc = D3D11_COMPARISON_NEVER;
			ComPtr<ID3D11SamplerState> ss; g_dev->CreateSamplerState(&d, &ss);
			samplers.push_back(ss);
		}

		float clear[4] = {0, 0, 0, 1};
		g_ctx->ClearRenderTargetView(rt[0].rtv.Get(), clear);
		g_ctx->ClearRenderTargetView(rt[1].rtv.Get(), clear);
		std::vector<float> abuf(512 * 4 * 4), hist(512 * 4, 0.0f);
		Audio prev = {};
		std::vector<Frame> shots;
		std::vector<uint32_t> last_groove_prev;
		double motion = 0.0; int motion_n = 0;
		std::vector<uint32_t> prev_px;
		int cur = 0;
		LARGE_INTEGER q0, q1, qf; QueryPerformanceFrequency(&qf); QueryPerformanceCounter(&q0);

		for (int fi = 0; fi <= frames; fi++) {
			float t = fi / FPS;
			Audio a = audio_at(t, fi ? &prev : nullptr, 1.0f / FPS);
			prev = a;
			fill_audio_texture(abuf, a, hist, t);
			D3D11_MAPPED_SUBRESOURCE m;
			g_ctx->Map(audio.t.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &m);
			for (int y = 0; y < 4; y++) memcpy((char *)m.pData + y * m.RowPitch, &abuf[y * 512 * 4], 512 * 16);
			g_ctx->Unmap(audio.t.Get(), 0);

			std::fill(e.cbdata.begin(), e.cbdata.end(), 0);
			float ident[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 0,0,0,1};
			set_floats(e, "ViewProj", ident, 16);
			float res[2] = {(float)W, (float)H}; set_floats(e, "resolution", res, 2);
			set1(e, "time", t);
			set4(e, "bands", a.bands); set4(e, "bands_raw", a.bands_raw); set4(e, "chronotensity", a.chrono);
			set4(e, "audio_bands_norm", a.bands_norm);
			set1(e, "beat_phase", a.beat_phase); set1(e, "bpm", a.bpm); set1(e, "beat_confidence", a.beat_conf);
			set1(e, "onset_strength", a.onset); set1(e, "rms", a.rms);
			set1(e, "kick_onset", a.kick); set1(e, "snare_onset", a.snare); set1(e, "hat_onset", a.hat);
			set1(e, "beat_1_4", a.b14); set1(e, "beat_1_8", a.b18); set1(e, "beat_1_16", a.b116);
			set1(e, "beat_2_1", a.b21); set1(e, "beat_4_1", a.b41); set1(e, "beat_count", (float)a.beat_count);
			set1(e, "audio_beat_pulse", a.beat_pulse); set1(e, "audio_energy", a.energy);
			set1(e, "audio_brightness", a.brightness); set1(e, "audio_trend", a.trend); set1(e, "audio_drop", a.drop);
			set1(e, "palette_id", 0); set1(e, "quality", 2);
			set1(e, "macro_energy", 0.5f); set1(e, "macro_chaos", 0.0f); set1(e, "macro_speed", 0.5f); set1(e, "macro_color", 0.5f);
			set1(e, "strobe_safety", 1.0f);
			set1(e, "has_input_source", feeds_input ? 1.0f : 0.0f);

			/* metadata defaults + reactions (macro_react 0.5 = as designed) */
			std::vector<float> vals(meta.params.size());
			for (size_t i = 0; i < meta.params.size(); i++) vals[i] = meta.params[i].def[0];
			float drive = 1.0f;
			if (meta.drive >= 0) { float d = meta.params[meta.drive].def[0]; drive = d > 0 ? vals[meta.drive] / d : vals[meta.drive]; }
			for (auto &r : meta.reactions) {
				float v = std::min(1.0f, std::max(0.0f, react_source(r.on, a)));
				switch (r.curve) { case 1: v = v * v; break; case 2: v = sqrtf(v); break; case 3: v = v > 0.5f ? 1.0f : 0.0f; break; case 4: v = v * v * v; break; }
				if (r.smoothing > 0) { float keep = powf(std::min(r.smoothing, 0.95f), (1.0f / FPS) / 0.05f); r.state = v + (r.state - v) * keep; v = r.state; } else r.state = v;
				const Param &p = meta.params[r.param];
				vals[r.param] += v * (p.mx - p.mn) * r.amount * drive;
				if (p.mx > p.mn) vals[r.param] = std::min(p.mx, std::max(p.mn, vals[r.param]));
			}
			for (size_t i = 0; i < meta.params.size(); i++) {
				float v4[4] = {vals[i], meta.params[i].def[1], meta.params[i].def[2], meta.params[i].def[3]};
				set_floats(e, meta.params[i].name, v4, 4);
			}

			if (e.cb) g_ctx->UpdateSubresource(e.cb.Get(), 0, nullptr, e.cbdata.data(), 0, 0);
			int next = cur ^ 1;
			ID3D11ShaderResourceView *null_srv[16] = {};
			g_ctx->PSSetShaderResources(0, 16, null_srv);
			g_ctx->OMSetRenderTargets(1, rt[next].rtv.GetAddressOf(), nullptr);
			g_ctx->ClearRenderTargetView(rt[next].rtv.Get(), clear);
			D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
			g_ctx->RSSetViewports(1, &vp);
			g_ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
			g_ctx->IASetInputLayout(nullptr);
			g_ctx->VSSetShader(e.vs.Get(), nullptr, 0);
			g_ctx->PSSetShader(e.ps.Get(), nullptr, 0);
			if (e.cb) g_ctx->PSSetConstantBuffers(0, 1, e.cb.GetAddressOf());
			for (auto &ts : e.tex_slots) {
				ID3D11ShaderResourceView *srv = fallback.srv.Get();
				if (ts.first == "audio_tex") srv = audio.srv.Get();
				else if (ts.first == "prev_tex") srv = rt[cur].srv.Get();
				else if ((ts.first == "image" || ts.first == "input_tex") && feeds_input) srv = image.srv.Get();
				else if (ts.first.rfind("logo_tex", 0) == 0) srv = logo_tex.srv.Get();
				g_ctx->PSSetShaderResources(ts.second, 1, &srv);
			}
			for (size_t i = 0; i < e.samplers.size(); i++)
				g_ctx->PSSetSamplers(e.samplers[i].first, 1, samplers[i].GetAddressOf());
			g_ctx->Draw(3, 0);
			cur = next;

			bool shot = fabsf(t - t_quiet) < 0.5f / FPS || fabsf(t - t_groove) < 0.5f / FPS || fabsf(t - t_kick) < 0.5f / FPS;
			bool sample_motion = t > MUSIC_START + 2.0f && fi % 6 == 0;
			if (shot || sample_motion) {
				auto px = read_back(rt[cur].t.Get(), meta.role == "overlay" ? &img : nullptr);
				if (sample_motion) {
					if (!prev_px.empty()) {
						double d = 0; for (int i = 0; i < W * H; i += 7) d += fabsf(luma(px[i]) - luma(prev_px[i]));
						motion += d / (W * H / 7); motion_n++;
					}
					prev_px = px;
				}
				if (shot && shots.size() < 3) shots.push_back({downsample2(px, W, H)});
			}
		}
		g_ctx->Flush();
		QueryPerformanceCounter(&q1);
		double ms_per_frame = (q1.QuadPart - q0.QuadPart) * 1000.0 / qf.QuadPart / (frames + 1);

		/* strip: quiet | groove | kick */
		std::vector<uint32_t> strip(OW * 3 * OH);
		double mean[3] = {}, dark[3] = {}, clip[3] = {};
		for (int s = 0; s < 3 && s < (int)shots.size(); s++)
			for (int y = 0; y < OH; y++) for (int x = 0; x < OW; x++) {
				uint32_t p = shots[s].px[y * OW + x];
				strip[y * OW * 3 + s * OW + x] = p;
				float l = luma(p); mean[s] += l; if (l < 0.03f) dark[s]++; if (l > 0.97f) clip[s]++;
			}
		double reac = 0;
		if (shots.size() == 3) for (int i = 0; i < OW * OH; i += 5) reac += fabsf(luma(shots[2].px[i]) - luma(shots[1].px[i]));
		reac /= (OW * OH / 5);
		for (int s = 0; s < 3; s++) { mean[s] /= OW * OH; dark[s] /= OW * OH; clip[s] /= OW * OH; }
		save_png((out / (id + ".png")).wstring().c_str(), strip, OW * 3, OH);
		save_jpg((out / (id + ".jpg")).wstring().c_str(), strip, OW * 3, OH);
		{
			const int tw = OW * 3 / 2, th = OH / 2;
			std::vector<uint32_t> half_px(tw * th);
			for (int y = 0; y < th; y++) for (int x = 0; x < tw; x++) {
				uint32_t acc[3] = {};
				for (int k = 0; k < 4; k++) {
					uint32_t p = strip[(y * 2 + k / 2) * OW * 3 + x * 2 + (k & 1)];
					acc[0] += p & 255; acc[1] += (p >> 8) & 255; acc[2] += (p >> 16) & 255;
				}
				half_px[y * tw + x] = (acc[0] / 4) | ((acc[1] / 4) << 8) | ((acc[2] / 4) << 16) | 0xFF000000u;
			}
			/* thin separator line at the bottom */
			for (int x = 0; x < tw; x++) half_px[(th - 1) * tw + x] = 0xFF808080u;
			thumbs.push_back({id, half_px});
		}

		char line[1024];
		snprintf(line, sizeof line,
		         "{\"id\":\"%s\",\"cat\":\"%s\",\"role\":\"%s\",\"input\":%s,\"ms\":%.3f,"
		         "\"mean\":[%.3f,%.3f,%.3f],\"dark\":[%.3f,%.3f,%.3f],\"clip\":[%.3f,%.3f,%.3f],"
		         "\"kick_vs_groove\":%.4f,\"motion\":%.4f,\"reactions\":%zu,\"params\":%zu}",
		         id.c_str(), cat.c_str(), meta.role.c_str(), meta.requires_input ? "true" : "false", ms_per_frame,
		         mean[0], mean[1], mean[2], dark[0], dark[1], dark[2], clip[0], clip[1], clip[2],
		         reac, motion_n ? motion / motion_n : 0.0, meta.reactions.size(), meta.params.size());
		metrics << (first ? "" : ",\n") << line;
		first = false;
		printf("%-28s %6.2f ms  mean %.2f/%.2f/%.2f  kick %.3f\n", id.c_str(), ms_per_frame, mean[0], mean[1], mean[2], reac);
		fflush(stdout);
	}
	metrics << "\n]\n";

	const int tw = OW * 3 / 2, th = OH / 2, per = 6;
	std::ofstream index(out / "sheets.txt");
	for (size_t s0 = 0; s0 < thumbs.size(); s0 += per) {
		size_t n = std::min<size_t>(per, thumbs.size() - s0);
		std::vector<uint32_t> sheet(tw * th * n);
		char name[64]; snprintf(name, sizeof name, "sheet_%02zu.png", s0 / per + 1);
		index << name << ":";
		for (size_t k = 0; k < n; k++) {
			memcpy(&sheet[k * tw * th], thumbs[s0 + k].second.data(), tw * th * 4);
			index << " " << thumbs[s0 + k].first;
		}
		index << "\n";
		save_png((out / name).wstring().c_str(), sheet, tw, (int)(th * n));
	}
	return 0;
}
