#include <directxtk/DDSTextureLoader.h>

#include <algorithm>
#include <cmath>
#include <string>
#include <vector>

namespace logger = SKSE::log;

namespace
{
	// ---------------------------------------------------------------- settings
	struct Settings
	{
		float snowSeconds = 300.f;
		float stormSeconds = 60.f;
		float forceCoverage = -1.f;
		float brightness = 1.f;
		float tile = 512.f;
		float fogStart = 8000.f;
		float fogEnd = 150000.f;
		std::string texture;
		std::vector<RE::FormID> storms;
	} g_cfg;

	constexpr auto INI = ".\\Data\\SKSE\\Plugins\\SnowCover.ini";

	std::string IniString(const char* a_sec, const char* a_key, const char* a_def)
	{
		char buf[512]{};
		GetPrivateProfileStringA(a_sec, a_key, a_def, buf, sizeof(buf), INI);
		return buf;
	}

	float IniFloat(const char* a_sec, const char* a_key, float a_def)
	{
		const auto s = IniString(a_sec, a_key, "");
		return s.empty() ? a_def : std::strtof(s.c_str(), nullptr);
	}

	void LoadSettings()
	{
		g_cfg.snowSeconds = std::max(1.f, IniFloat("General", "SnowSeconds", 300.f));
		g_cfg.stormSeconds = std::max(1.f, IniFloat("General", "StormSeconds", 60.f));
		g_cfg.forceCoverage = IniFloat("General", "ForceCoverage", -1.f);
		g_cfg.brightness = IniFloat("Look", "Brightness", 1.f);
		g_cfg.tile = std::max(16.f, IniFloat("Look", "TextureTile", 512.f));
		g_cfg.fogStart = IniFloat("Look", "FogStart", 8000.f);
		g_cfg.fogEnd = std::max(g_cfg.fogStart + 1.f, IniFloat("Look", "FogEnd", 150000.f));
		g_cfg.texture = IniString("Look", "Texture", "Data\\textures\\landscape\\snow01.dds");

		const auto list = IniString("General", "StormWeathers", "0x000C8221");
		const char* p = list.c_str();
		while (*p) {
			char* end = nullptr;
			const auto id = std::strtoul(p, &end, 16);
			if (end == p) {
				++p;
				continue;
			}
			g_cfg.storms.push_back(static_cast<RE::FormID>(id));
			p = end;
		}
	}

	// ---------------------------------------------------------------- weather state
	float g_coverage = 0.f;  // 0..1
	bool  g_storm = false;   // was the latest snowfall a storm
	RE::FormID g_lastWeather = 0;

	bool IsExterior()
	{
		const auto player = RE::PlayerCharacter::GetSingleton();
		const auto cell = player ? player->GetParentCell() : nullptr;
		return cell && !cell->IsInteriorCell();
	}

	void UpdateCoverage(float a_delta)
	{
		const auto sky = RE::Sky::GetSingleton();
		// Interiors keep the value frozen
		if (!sky || !IsExterior()) {
			return;
		}
		const auto weather = sky->currentWeather;
		if (!weather) {
			return;
		}
		const bool snowing = weather->data.flags.any(RE::TESWeather::WeatherDataFlag::kSnow);
		const auto id = weather->GetFormID();
		if (id != g_lastWeather) {
			g_lastWeather = id;
			logger::info("weather {:08X}, snow={}", id, snowing);
		}
		if (snowing) {
			g_storm = std::ranges::find(g_cfg.storms, id) != g_cfg.storms.end();
		}
		const float step = a_delta / (g_storm ? g_cfg.stormSeconds : g_cfg.snowSeconds);
		g_coverage = std::clamp(g_coverage + (snowing ? step : -step), 0.f, 1.f);
	}

	// ---------------------------------------------------------------- shader
	constexpr char SHADER[] = R"(
cbuffer C : register(b0)
{
	float4 camPos, fwd, up, right;
	float4 frustum;   // left, right, top, bottom
	float4 params;    // near, far, coverage, brightness
	float4 viewport;  // x, y, width, height
	float4 sunDir, sunColor, ambient;
	float4 fogColor;  // rgb, has texture
	float4 ranges;    // fog start, fog end, tile
};
Texture2D snowTex : register(t0);
SamplerState samp : register(s0);

float hash(float2 p) { return frac(sin(dot(p, float2(127.1, 311.7))) * 43758.5453); }
float noise(float2 p)
{
	float2 i = floor(p), f = frac(p);
	f = f * f * (3 - 2 * f);
	return lerp(lerp(hash(i), hash(i + float2(1, 0)), f.x),
	            lerp(hash(i + float2(0, 1)), hash(i + float2(1, 1)), f.x), f.y);
}

float4 main(float4 pos : SV_Position) : SV_Target0
{
	float2 uv = (pos.xy - viewport.xy) / viewport.zw;
	float n = params.x, f = params.y;
	float dist = n * f / max(f - pos.z * (f - n), 0.0001);
	float3 ray = fwd.xyz + right.xyz * lerp(frustum.x, frustum.y, uv.x)
	                     + up.xyz * lerp(frustum.z, frustum.w, uv.y);
	float3 wp = camPos.xyz + ray * dist;

	float3 nrm = normalize(cross(ddx(wp), ddy(wp)));
	if (nrm.z < 0) nrm = -nrm;

	float patches = noise(wp.xy / 180.0) * 0.65 + noise(wp.xy / 45.0) * 0.35;
	float alpha = saturate(params.z * 1.4 - patches * 0.4) * smoothstep(0.55, 0.85, nrm.z);
	clip(alpha - 0.003);

	float3 albedo = fogColor.w > 0.5
		? snowTex.Sample(samp, wp.xy / ranges.z).rgb
		: float3(0.82, 0.85, 0.9) * (0.93 + 0.07 * noise(wp.xy / 12.0));
	float3 color = albedo * (ambient.rgb + sunColor.rgb * saturate(dot(nrm, sunDir.xyz))) * params.w;
	color = lerp(color, fogColor.rgb, saturate((length(ray) * dist - ranges.x) / (ranges.y - ranges.x)));
	return float4(color, alpha);
}
)";

	struct Float4 { float x, y, z, w; };
	struct Constants
	{
		Float4 camPos, fwd, up, right, frustum, params, viewport, sunDir, sunColor, ambient, fogColor, ranges;
	};

	ID3D11PixelShader*        g_ps = nullptr;
	ID3D11Buffer*             g_cb = nullptr;
	ID3D11BlendState*         g_blend = nullptr;
	ID3D11DepthStencilState*  g_depth = nullptr;
	ID3D11SamplerState*       g_sampler = nullptr;
	ID3D11ShaderResourceView* g_texture = nullptr;
	bool                      g_ready = false;

	thread_local bool g_drawingLand = false;

	void CreateResources(ID3D11Device* a_device)
	{
		ID3DBlob* code = nullptr;
		ID3DBlob* error = nullptr;
		if (FAILED(D3DCompile(SHADER, sizeof(SHADER) - 1, nullptr, nullptr, nullptr, "main", "ps_5_0",
				D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &error))) {
			logger::error("shader: {}", error ? static_cast<const char*>(error->GetBufferPointer()) : "unknown");
			return;
		}
		const auto psOk = a_device->CreatePixelShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &g_ps);
		code->Release();

		D3D11_BUFFER_DESC bd{};
		bd.ByteWidth = sizeof(Constants);
		bd.Usage = D3D11_USAGE_DYNAMIC;
		bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
		bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
		const auto cbOk = a_device->CreateBuffer(&bd, nullptr, &g_cb);

		// Blend colour into target 0 only, leave motion vectors, normals etc. alone
		CD3D11_BLEND_DESC blend{ CD3D11_DEFAULT{} };
		blend.IndependentBlendEnable = TRUE;
		for (auto& rt : blend.RenderTarget) {
			rt.RenderTargetWriteMask = 0;
		}
		auto& rt0 = blend.RenderTarget[0];
		rt0.BlendEnable = TRUE;
		rt0.SrcBlend = D3D11_BLEND_SRC_ALPHA;
		rt0.DestBlend = D3D11_BLEND_INV_SRC_ALPHA;
		rt0.RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_RED | D3D11_COLOR_WRITE_ENABLE_GREEN | D3D11_COLOR_WRITE_ENABLE_BLUE;
		const auto blendOk = a_device->CreateBlendState(&blend, &g_blend);

		CD3D11_DEPTH_STENCIL_DESC depth{ CD3D11_DEFAULT{} };
		depth.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ZERO;
		depth.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
		const auto depthOk = a_device->CreateDepthStencilState(&depth, &g_depth);

		CD3D11_SAMPLER_DESC sampler{ CD3D11_DEFAULT{} };
		sampler.AddressU = sampler.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
		const auto sampOk = a_device->CreateSamplerState(&sampler, &g_sampler);

		const std::wstring path(g_cfg.texture.begin(), g_cfg.texture.end());
		if (FAILED(DirectX::CreateDDSTextureFromFile(a_device, path.c_str(), nullptr, &g_texture))) {
			logger::info("no loose snow texture, using procedural snow");
		}

		g_ready = SUCCEEDED(psOk) && SUCCEEDED(cbOk) && SUCCEEDED(blendOk) && SUCCEEDED(depthOk) && SUCCEEDED(sampOk);
		logger::info("D3D resources ready={}", g_ready);
	}

	bool FillConstants(Constants& c, const D3D11_VIEWPORT& vp)
	{
		const auto playerCam = RE::PlayerCamera::GetSingleton();
		const auto sky = RE::Sky::GetSingleton();
		if (!playerCam || !playerCam->cameraRoot || !sky || playerCam->cameraRoot->GetChildren().empty()) {
			return false;
		}
		const auto camera = netimmerse_cast<RE::NiCamera*>(playerCam->cameraRoot->GetChildren()[0].get());
		if (!camera) {
			return false;
		}
		const auto& f = camera->GetRuntimeData2().viewFrustum;
		const auto& m = camera->world.rotate;
		const auto& t = camera->world.translate;

		// NiCamera local axes: X = forward, Y = up, Z = right
		c.camPos = { t.x, t.y, t.z, 0 };
		c.fwd = { m.entry[0][0], m.entry[1][0], m.entry[2][0], 0 };
		c.up = { m.entry[0][1], m.entry[1][1], m.entry[2][1], 0 };
		c.right = { m.entry[0][2], m.entry[1][2], m.entry[2][2], 0 };
		c.frustum = { f.fLeft, f.fRight, f.fTop, f.fBottom };
		c.params = { f.fNear, f.fFar, g_coverage, g_cfg.brightness };
		c.viewport = { vp.TopLeftX, vp.TopLeftY, vp.Width, vp.Height };

		c.sunDir = { 0, 0, 1, 0 };
		if (sky->sun && sky->sun->light) {
			const auto& s = reinterpret_cast<RE::NiAVObject*>(sky->sun->light.get())->world.rotate;
			c.sunDir = { -s.entry[0][0], -s.entry[1][0], -s.entry[2][0], 0 };
		}
		// TESWeather colour slots: 1 = fog near, 3 = ambient, 4 = sunlight
		const auto& fog = sky->skyColor[1];
		const auto& amb = sky->skyColor[3];
		const auto& sun = sky->skyColor[4];
		c.sunColor = { sun.red * 0.7f, sun.green * 0.7f, sun.blue * 0.7f, 0 };
		c.ambient = { amb.red, amb.green, amb.blue, 0 };
		c.fogColor = { fog.red, fog.green, fog.blue, g_texture ? 1.f : 0.f };
		c.ranges = { g_cfg.fogStart, g_cfg.fogEnd, g_cfg.tile, 0 };
		return true;
	}

	// ---------------------------------------------------------------- draw hook
	using DrawIndexed_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
	DrawIndexed_t g_drawIndexed = nullptr;

	void STDMETHODCALLTYPE DrawIndexedHook(ID3D11DeviceContext* ctx, UINT count, UINT start, INT base)
	{
		g_drawIndexed(ctx, count, start, base);

		if (!g_drawingLand || !g_ready || g_coverage <= 0.f) {
			return;
		}
		D3D11_VIEWPORT vp{};
		UINT num = 1;
		ctx->RSGetViewports(&num, &vp);
		// Skip small targets (cubemaps): their camera is not the player's
		if (num == 0 || vp.Width < 640.f) {
			return;
		}
		Constants data{};
		D3D11_MAPPED_SUBRESOURCE map{};
		if (!FillConstants(data, vp) || FAILED(ctx->Map(g_cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) {
			return;
		}
		std::memcpy(map.pData, &data, sizeof(data));
		ctx->Unmap(g_cb, 0);

		// Save the game's state
		ID3D11PixelShader* ps = nullptr;
		ID3D11Buffer* cb = nullptr;
		ID3D11ShaderResourceView* srv = nullptr;
		ID3D11SamplerState* sampler = nullptr;
		ID3D11BlendState* blend = nullptr;
		ID3D11DepthStencilState* depth = nullptr;
		FLOAT factor[4]{};
		UINT mask = 0, stencil = 0;
		ctx->PSGetShader(&ps, nullptr, nullptr);
		ctx->PSGetConstantBuffers(0, 1, &cb);
		ctx->PSGetShaderResources(0, 1, &srv);
		ctx->PSGetSamplers(0, 1, &sampler);
		ctx->OMGetBlendState(&blend, factor, &mask);
		ctx->OMGetDepthStencilState(&depth, &stencil);

		// Redraw the same terrain with the snow shader
		ctx->PSSetShader(g_ps, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, &g_cb);
		ctx->PSSetShaderResources(0, 1, &g_texture);
		ctx->PSSetSamplers(0, 1, &g_sampler);
		ctx->OMSetBlendState(g_blend, nullptr, 0xFFFFFFFF);
		ctx->OMSetDepthStencilState(g_depth, 0);
		g_drawIndexed(ctx, count, start, base);

		// Restore
		ctx->PSSetShader(ps, nullptr, 0);
		ctx->PSSetConstantBuffers(0, 1, &cb);
		ctx->PSSetShaderResources(0, 1, &srv);
		ctx->PSSetSamplers(0, 1, &sampler);
		ctx->OMSetBlendState(blend, factor, mask);
		ctx->OMSetDepthStencilState(depth, stencil);
		for (IUnknown* o : { static_cast<IUnknown*>(ps), static_cast<IUnknown*>(cb), static_cast<IUnknown*>(srv),
				 static_cast<IUnknown*>(sampler), static_cast<IUnknown*>(blend), static_cast<IUnknown*>(depth) }) {
			if (o) {
				o->Release();
			}
		}
	}

	// ---------------------------------------------------------------- D3D creation hook (IAT)
	decltype(&D3D11CreateDeviceAndSwapChain) g_createDevice = nullptr;

	HRESULT WINAPI CreateDeviceHook(IDXGIAdapter* a, D3D_DRIVER_TYPE b, HMODULE c, UINT d, const D3D_FEATURE_LEVEL* e,
		UINT f, UINT g, const DXGI_SWAP_CHAIN_DESC* h, IDXGISwapChain** i, ID3D11Device** device,
		D3D_FEATURE_LEVEL* k, ID3D11DeviceContext** context)
	{
		const auto hr = g_createDevice(a, b, c, d, e, f, g, h, i, device, k, context);
		if (SUCCEEDED(hr) && device && *device && context && *context && !g_drawIndexed) {
			CreateResources(*device);
			auto vtbl = *reinterpret_cast<void***>(*context);
			DWORD old = 0;
			if (VirtualProtect(&vtbl[12], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
				g_drawIndexed = reinterpret_cast<DrawIndexed_t>(vtbl[12]);
				vtbl[12] = reinterpret_cast<void*>(&DrawIndexedHook);
				VirtualProtect(&vtbl[12], sizeof(void*), old, &old);
				logger::info("DrawIndexed hooked");
			}
		}
		return hr;
	}

	bool PatchIAT(const char* a_dll, const char* a_func, void* a_hook, void** a_original)
	{
		const auto base = reinterpret_cast<std::uint8_t*>(GetModuleHandleW(nullptr));
		const auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(base);
		const auto nt = reinterpret_cast<IMAGE_NT_HEADERS*>(base + dos->e_lfanew);
		const auto& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
		for (auto desc = reinterpret_cast<IMAGE_IMPORT_DESCRIPTOR*>(base + dir.VirtualAddress); desc->Name; ++desc) {
			if (_stricmp(reinterpret_cast<const char*>(base + desc->Name), a_dll) != 0) {
				continue;
			}
			auto names = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->OriginalFirstThunk);
			auto addrs = reinterpret_cast<IMAGE_THUNK_DATA*>(base + desc->FirstThunk);
			for (; names->u1.AddressOfData; ++names, ++addrs) {
				if (IMAGE_SNAP_BY_ORDINAL(names->u1.Ordinal)) {
					continue;
				}
				const auto import = reinterpret_cast<IMAGE_IMPORT_BY_NAME*>(base + names->u1.AddressOfData);
				if (std::strcmp(import->Name, a_func) != 0) {
					continue;
				}
				DWORD old = 0;
				VirtualProtect(&addrs->u1.Function, sizeof(void*), PAGE_READWRITE, &old);
				*a_original = reinterpret_cast<void*>(addrs->u1.Function);
				addrs->u1.Function = reinterpret_cast<ULONG_PTR>(a_hook);
				VirtualProtect(&addrs->u1.Function, sizeof(void*), old, &old);
				return true;
			}
		}
		return false;
	}

	// ---------------------------------------------------------------- game hooks
	struct SetupGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			func(a_shader, a_pass, a_flags);
			using Flag = RE::BSShaderProperty::EShaderPropertyFlag;
			g_drawingLand = a_pass && a_pass->shaderProperty &&
			                a_pass->shaderProperty->flags.any(Flag::kMultiTextureLandscape, Flag::kLODLandscape) &&
			                IsExterior();
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct RestoreGeometry
	{
		static void thunk(RE::BSShader* a_shader, RE::BSRenderPass* a_pass, std::uint32_t a_flags)
		{
			g_drawingLand = false;
			func(a_shader, a_pass, a_flags);
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	struct PlayerUpdate
	{
		static void thunk(RE::PlayerCharacter* a_player, float a_delta)
		{
			func(a_player, a_delta);
			UpdateCoverage(a_delta);  // delta is real time and stops in pausing menus
			if (g_cfg.forceCoverage >= 0.f) {
				g_coverage = std::min(g_cfg.forceCoverage, 1.f);
			}
		}
		static inline REL::Relocation<decltype(thunk)> func;
	};

	void InstallGameHooks()
	{
		REL::Relocation<std::uintptr_t> lighting{ RE::VTABLE_BSLightingShader[0] };
		SetupGeometry::func = lighting.write_vfunc(0x6, SetupGeometry::thunk);
		RestoreGeometry::func = lighting.write_vfunc(0x7, RestoreGeometry::thunk);

		REL::Relocation<std::uintptr_t> player{ RE::VTABLE_PlayerCharacter[0] };
		PlayerUpdate::func = player.write_vfunc(0xAD, PlayerUpdate::thunk);
	}

	// ---------------------------------------------------------------- co-save
	constexpr std::uint32_t RECORD = 'SNWC';

	void Save(SKSE::SerializationInterface* a_intf)
	{
		if (a_intf->OpenRecord(RECORD, 1)) {
			a_intf->WriteRecordData(g_coverage);
			a_intf->WriteRecordData(g_storm);
		}
	}

	void Load(SKSE::SerializationInterface* a_intf)
	{
		std::uint32_t type = 0, version = 0, length = 0;
		while (a_intf->GetNextRecordInfo(type, version, length)) {
			if (type == RECORD && version == 1) {
				a_intf->ReadRecordData(g_coverage);
				a_intf->ReadRecordData(g_storm);
			}
		}
	}

	void Revert(SKSE::SerializationInterface*)
	{
		g_coverage = 0.f;
		g_storm = false;
	}

	void SetupLog()
	{
		auto dir = SKSE::log::log_directory();
		if (!dir) {
			return;
		}
		*dir /= "SnowCover.log";
		auto sink = std::make_shared<spdlog::sinks::basic_file_sink_mt>(dir->string(), true);
		auto log = std::make_shared<spdlog::logger>("SnowCover", std::move(sink));
		log->set_level(spdlog::level::info);
		log->flush_on(spdlog::level::info);
		spdlog::set_default_logger(std::move(log));
	}
}

SKSEPluginLoad(const SKSE::LoadInterface* a_skse)
{
	SKSE::Init(a_skse);
	SetupLog();

	if (REL::Module::IsVR()) {
		logger::error("VR is not supported");
		return false;
	}
	LoadSettings();

	if (!PatchIAT("d3d11.dll", "D3D11CreateDeviceAndSwapChain", reinterpret_cast<void*>(&CreateDeviceHook),
			reinterpret_cast<void**>(&g_createDevice))) {
		logger::error("could not hook D3D11CreateDeviceAndSwapChain");
		return false;
	}
	InstallGameHooks();

	const auto serial = SKSE::GetSerializationInterface();
	serial->SetUniqueID(RECORD);
	serial->SetSaveCallback(Save);
	serial->SetLoadCallback(Load);
	serial->SetRevertCallback(Revert);

	logger::info("loaded, runtime {}", REL::Module::get().version().string());
	return true;
}
