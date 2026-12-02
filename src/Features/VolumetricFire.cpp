#include "VolumetricFire.h"

#include <DirectXTex.h>
#include <imgui.h>

#include "Deferred.h"
#include "Features/Effects11/D3D11StateBackup.h"
#include "Globals.h"
#include "I18n/I18n.h"
#include "State.h"
#include "Utils/D3D.h"

#define I18N_KEY_PREFIX "feature.volumetric_fire."

NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(
	VolumetricFire::Settings,
	Enabled,
	MaxDistance,
	Quality,
	MaxFires,
	Intensity,
	SizeScale,
	HideFlameCards,
	ShowBounds)

namespace
{
	constexpr int kMaxFiresLimit = 32;
	constexpr uint32_t kScanInterval = 15;  // frames between reference scans
	constexpr float kStepVox[3] = { 2.0f, 1.25f, 0.9f };

	std::string Lower(std::string a_s)
	{
		std::transform(a_s.begin(), a_s.end(), a_s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
		std::replace(a_s.begin(), a_s.end(), '/', '\\');
		return a_s;
	}

	float SrgbToLinear(float c)
	{
		c /= 255.0f;
		return c <= 0.04045f ? c / 12.92f : std::pow((c + 0.055f) / 1.055f, 2.4f);
	}

	float Get(const json& a_j, const char* a_key, float a_default)
	{
		auto it = a_j.find(a_key);
		return it != a_j.end() && it->is_number() ? it->get<float>() : a_default;
	}

	float3 Get3(const json& a_j, const char* a_key, float3 a_default)
	{
		auto it = a_j.find(a_key);
		if (it == a_j.end() || !it->is_array() || it->size() != 3)
			return a_default;
		return { (*it)[0].get<float>(), (*it)[1].get<float>(), (*it)[2].get<float>() };
	}

	// one frame: a BC7 3D texture with its mips
	winrt::com_ptr<ID3D11ShaderResourceView> LoadVolume(const std::filesystem::path& a_path)
	{
		DirectX::ScratchImage image;
		if (FAILED(DirectX::LoadFromDDSFile(a_path.c_str(), DirectX::DDS_FLAGS_NONE, nullptr, image)))
			return nullptr;
		if (image.GetMetadata().dimension != DirectX::TEX_DIMENSION_TEXTURE3D)
			return nullptr;
		winrt::com_ptr<ID3D11ShaderResourceView> srv;
		if (FAILED(DirectX::CreateShaderResourceView(globals::d3d::device, image.GetImages(), image.GetImageCount(), image.GetMetadata(), srv.put())))
			return nullptr;
		return srv;
	}
}

////////////////////////////////////////////////////////////////////////////////////

void VolumetricFire::RestoreDefaultSettings()
{
	settings = {};
}

void VolumetricFire::LoadSettings(json& o_json)
{
	settings = o_json;
	settings.MaxFires = std::clamp(settings.MaxFires, 1, kMaxFiresLimit);
	settings.Quality = std::clamp(settings.Quality, 0, 2);
}

void VolumetricFire::SaveSettings(json& o_json)
{
	o_json = settings;
}

void VolumetricFire::DrawSettings()
{
	ImGui::Checkbox(T(TKEY("enable"), "Enable"), &settings.Enabled);
	ImGui::SliderFloat(T(TKEY("max_distance"), "Max Distance"), &settings.MaxDistance, 500.0f, 8000.0f, "%.0f units");
	if (auto _tt = Util::HoverTooltipWrapper())
		ImGui::Text("%s", T(TKEY("max_distance_tip"), "Fires farther than this keep their mesh flames."));
	const char* qualities[] = { "Low", "Medium", "High" };
	ImGui::SliderInt(T(TKEY("quality"), "Quality"), &settings.Quality, 0, 2, qualities[std::clamp(settings.Quality, 0, 2)]);
	ImGui::SliderInt(T(TKEY("max_fires"), "Max Fires"), &settings.MaxFires, 1, kMaxFiresLimit);
	ImGui::SliderFloat(T(TKEY("intensity"), "Intensity"), &settings.Intensity, 0.0f, 4.0f, "%.2f");
	ImGui::SliderFloat(T(TKEY("size"), "Size"), &settings.SizeScale, 0.25f, 3.0f, "%.2f");
	ImGui::Checkbox(T(TKEY("hide_cards"), "Hide Mesh Flames Where Drawn"), &settings.HideFlameCards);
	if (!settings.Enabled || !settings.HideFlameCards)
		UnhideAll();
}

void VolumetricFire::DrawDebugSection()
{
	ImGui::Checkbox("Show Bounds", &settings.ShowBounds);
	ImGui::Text("Kinds loaded: %d", static_cast<int>(kinds.size()));
	for (auto& k : kinds)
		ImGui::BulletText("%s: %d frames at %.0f fps", k.name.c_str(), static_cast<int>(k.frames.size()), k.fps);
	ImGui::Text("Fires tracked: %d, drawn last frame: %d", static_cast<int>(tracked.size()), drawnLastFrame);
}

void VolumetricFire::SetupResources()
{
	auto device = globals::d3d::device;

	fireCB = eastl::make_unique<ConstantBuffer>(ConstantBufferDesc<FireCB>(), "VolumetricFire::FireCB");

	D3D11_SAMPLER_DESC samplerDesc{};
	samplerDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
	samplerDesc.AddressU = samplerDesc.AddressV = samplerDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
	samplerDesc.MaxAnisotropy = 1;
	samplerDesc.MaxLOD = D3D11_FLOAT32_MAX;
	DX::ThrowIfFailed(device->CreateSamplerState(&samplerDesc, volumeSampler.put()));

	// rgb added, the scene behind multiplied by the smoke's transmittance (alpha); alpha left as it was
	D3D11_BLEND_DESC blendDesc{};
	blendDesc.RenderTarget[0].BlendEnable = TRUE;
	blendDesc.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].DestBlend = D3D11_BLEND_SRC_ALPHA;
	blendDesc.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ZERO;
	blendDesc.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
	blendDesc.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
	blendDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
	DX::ThrowIfFailed(device->CreateBlendState(&blendDesc, blendState.put()));

	D3D11_RASTERIZER_DESC rasterDesc{};
	rasterDesc.FillMode = D3D11_FILL_SOLID;
	rasterDesc.CullMode = D3D11_CULL_NONE;
	rasterDesc.DepthClipEnable = FALSE;
	rasterDesc.ScissorEnable = TRUE;
	DX::ThrowIfFailed(device->CreateRasterizerState(&rasterDesc, rasterState.put()));

	D3D11_DEPTH_STENCIL_DESC depthDesc{};
	depthDesc.DepthEnable = FALSE;
	depthDesc.StencilEnable = FALSE;
	DX::ThrowIfFailed(device->CreateDepthStencilState(&depthDesc, depthState.put()));

	CompileShaders();
	LoadKinds();
}

void VolumetricFire::ClearShaderCache()
{
	fireVS = nullptr;
	firePS = nullptr;
	CompileShaders();
}

void VolumetricFire::CompileShaders()
{
	if (auto vs = reinterpret_cast<ID3D11VertexShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "vs_5_0", "MainVS")))
		fireVS.attach(vs);
	if (auto ps = reinterpret_cast<ID3D11PixelShader*>(Util::CompileShader(L"Data\\Shaders\\VolumetricFire\\VolumetricFire.hlsl", {}, "ps_5_0", "MainPS")))
		firePS.attach(ps);
}

void VolumetricFire::LoadKinds()
{
	kinds.clear();
	baseKind.clear();
	kindsLoaded = true;
	const std::filesystem::path root = "Data\\Shaders\\VolumetricFire";
	std::error_code ec;
	if (!std::filesystem::is_directory(root, ec)) {
		logger::warn("[VolumetricFire] {} not found: no fire kinds installed", root.string());
		return;
	}
	for (auto& dir : std::filesystem::directory_iterator(root, ec)) {
		if (!dir.is_directory())
			continue;
		const auto name = dir.path().filename().string();
		const auto jsonPath = dir.path() / (name + ".json");
		if (!std::filesystem::exists(jsonPath, ec))
			continue;
		try {
			std::ifstream f(jsonPath);
			json j = json::parse(f);
			Kind k;
			k.name = name;
			k.fps = Get(j, "fps", 60.0f);
			k.sizeUnits = Get3(j, "sizeUnits", k.sizeUnits);
			k.originUnits = Get3(j, "originUnits", k.originUnits);
			k.refFlameRadius = Get(j, "refFlameRadius", k.refFlameRadius);
			k.anchorDrop = Get(j, "anchorDrop", k.anchorDrop);
			k.resolution = Get3(j, "resolution", k.resolution);
			k.flamePeak = Get(j, "flamePeak", 1.0f);
			k.densityPeak = Get(j, "densityPeak", 1.0f);
			k.voxelCm = Get(j, "voxelCm", 1.0f);
			for (auto& m : j.value("models", json::array()))
				k.models.push_back(Lower(m.get<std::string>()));
			for (auto& t : j.value("flameTextures", json::array()))
				k.flameTextures.push_back(Lower(t.get<std::string>()));
			const json look = j.value("look", json::object());
			for (auto& g : look.value("Gradient", json::array())) {
				if (g.size() == 4 && k.gradient.size() < 16)
					k.gradient.push_back({ g[0].get<float>(), SrgbToLinear(g[1].get<float>()), SrgbToLinear(g[2].get<float>()), SrgbToLinear(g[3].get<float>()) });
			}
			const float3 scatter = Get3(look, "ScatterColour", { 1.0f, 0.42f, 0.12f });
			k.p[0] = { Get(look, "FlameGain", 1.1f), Get(look, "Emission", 1.5f), Get(look, "ShapePow", 2.2f), Get(look, "Intensity", 1.0f) };
			k.p[1] = { 0.0f, 1.0f, Get(look, "RemapRamp", 1.0f), Get(look, "GradEnd", 1.0f) };
			k.p[2] = { Get(look, "SharpFlames", 2.0f), Get(look, "SharpTemp", 0.0f), Get(look, "SharpSmoke", 1.5f), Get(look, "SharpMip", 2.0f) };
			k.p[3] = { Get(look, "SmokeAbsorb", 0.35f), Get(look, "SmokeAlbedo", 0.25f), Get(look, "SmokeAmbient", 0.3f), Get(look, "FlameAbsorb", 0.0f) };
			k.p[4] = { Get(look, "ScatterGain", 6.0f), Get(look, "ScatterMip", 4.0f), Get(look, "ShadowDensity", 1.0f), Get(look, "ShadowSteps", 3.0f) };
			k.p[5] = { scatter.x, scatter.y, scatter.z, Get(look, "ShadowVox", 12.0f) };
			k.p[6] = { Get(look, "StepVox", 1.25f), Get(look, "MaxSteps", 256.0f), k.flamePeak, Get(look, "SmokeClear", 2.0f) };
			k.p[7] = { Get(look, "Yellow", 0.6f), Get(look, "CoreKnee", 3.0f), Get(look, "YellowLo", 0.2f), Get(look, "YellowHi", 0.45f) };
			if (k.gradient.size() < 2)
				k.gradient = { { 0.0f, 0.06f, 0.01f, 0.0f }, { 1.0f, 1.0f, 0.45f, 0.1f } };

			const int frames = j.value("frames", 0);
			for (int i = 0; i < frames; i++) {
				auto srv = LoadVolume(dir.path() / std::format("frame_{:03d}.dds", i));
				if (!srv) {
					logger::warn("[VolumetricFire] {}: frame {} missing or not a 3D texture", name, i);
					break;
				}
				k.frames.push_back(std::move(srv));
			}
			if (k.frames.empty() || k.models.empty()) {
				logger::warn("[VolumetricFire] {}: no frames or no models, skipped", name);
				continue;
			}
			if (k.flameTextures.empty())
				k.flameTextures.push_back("fireatlas");
			logger::info("[VolumetricFire] kind {}: {} frames at {} fps, {} model patterns", name, k.frames.size(), k.fps, k.models.size());
			kinds.push_back(std::move(k));
		} catch (const std::exception& e) {
			logger::error("[VolumetricFire] {}: {}", jsonPath.string(), e.what());
		}
	}
}

int VolumetricFire::KindOfBase(RE::TESBoundObject* a_base)
{
	auto it = baseKind.find(a_base->GetFormID());
	if (it != baseKind.end())
		return it->second;
	int result = -1;
	if (auto model = a_base->As<RE::TESModel>(); model && model->GetModel()) {
		const std::string path = Lower(model->GetModel());
		for (int k = 0; k < static_cast<int>(kinds.size()) && result < 0; k++) {
			for (auto& m : kinds[k].models) {
				if (path.find(m) != std::string::npos) {
					result = k;
					break;
				}
			}
		}
	}
	baseKind.emplace(a_base->GetFormID(), result);
	return result;
}

void VolumetricFire::SetCardsHidden(Tracked& a_fire, bool a_hidden)
{
	if (a_fire.hidden == a_hidden)
		return;
	for (auto& card : a_fire.cards) {
		if (card)
			card->SetAppCulled(a_hidden);
	}
	a_fire.hidden = a_hidden;
}

void VolumetricFire::UnhideAll()
{
	for (auto& [id, fire] : tracked)
		SetCardsHidden(fire, false);
}

void VolumetricFire::GameReset()
{
	UnhideAll();
	tracked.clear();
	scanCountdown = 0;
}

// the loaded references near the camera that are a fire kind: their flame cards found, new ones tracked, gone ones dropped
void VolumetricFire::ScanFires()
{
	auto tes = RE::TES::GetSingleton();
	auto player = RE::PlayerCharacter::GetSingleton();
	if (!tes || !player || !player->GetParentCell())
		return;

	for (auto& [id, fire] : tracked)
		fire.seen = false;

	const float radius = settings.MaxDistance * 1.25f;
	tes->ForEachReferenceInRange(player, radius, [&](RE::TESObjectREFR* a_ref) {
		if (!a_ref || a_ref->IsDisabled() || a_ref->IsDeleted())
			return RE::BSContainer::ForEachResult::kContinue;
		auto base = a_ref->GetBaseObject();
		if (!base)
			return RE::BSContainer::ForEachResult::kContinue;
		const int kind = KindOfBase(base);
		if (kind < 0)
			return RE::BSContainer::ForEachResult::kContinue;
		auto root = a_ref->Get3D();
		if (!root)
			return RE::BSContainer::ForEachResult::kContinue;

		auto& fire = tracked[a_ref->GetFormID()];
		fire.seen = true;
		if (fire.root.get() != root) {
			SetCardsHidden(fire, false);
			fire.cards.clear();
			fire.ref = a_ref->GetHandle();
			fire.root.reset(root);
			fire.kind = static_cast<uint32_t>(kind);
			fire.phase = static_cast<float>((a_ref->GetFormID() * 2654435761u) % 10007u) / 10007.0f * 60.0f;
			const auto& textures = kinds[kind].flameTextures;
			RE::BSVisit::TraverseScenegraphGeometries(root, [&](RE::BSGeometry* a_geom) {
				auto prop = a_geom->GetGeometryRuntimeData().shaderProperty.get();
				auto effect = prop ? netimmerse_cast<RE::BSEffectShaderProperty*>(prop) : nullptr;
				auto material = effect ? effect->GetMaterial() : nullptr;
				if (material && !material->sourceTexturePath.empty()) {
					const std::string tex = Lower(material->sourceTexturePath.c_str());
					for (auto& t : textures) {
						if (tex.find(t) != std::string::npos) {
							fire.cards.emplace_back(a_geom);
							break;
						}
					}
				}
				return RE::BSVisit::BSVisitControl::kContinue;
			});
		}
		return RE::BSContainer::ForEachResult::kContinue;
	});

	for (auto it = tracked.begin(); it != tracked.end();) {
		if (!it->second.seen || it->second.cards.empty()) {
			SetCardsHidden(it->second, false);
			it = tracked.erase(it);
		} else {
			++it;
		}
	}
}

void VolumetricFire::DrawFires()
{
	drawnLastFrame = 0;
	if (!kindsLoaded)
		LoadKinds();
	if (!settings.Enabled || kinds.empty() || !fireVS || !firePS) {
		if (!tracked.empty()) {
			UnhideAll();
			tracked.clear();
		}
		return;
	}
	if (globals::state->IsFullScreenMenuOpen())
		return;

	clockSeconds += globals::game::deltaTime ? static_cast<double>(*globals::game::deltaTime) : 1.0 / 60.0;

	if (scanCountdown == 0) {
		ScanFires();
		scanCountdown = kScanInterval;
	}
	scanCountdown--;

	// the nearest fires within range, with their boxes; the others show their mesh flames
	const auto& fb = globals::game::frameBufferCached;
	const float4 eye4 = fb.GetCameraPosAdjust();
	const RE::NiPoint3 eye{ eye4.x, eye4.y, eye4.z };

	struct Draw
	{
		Tracked* fire;
		float distance;
		RE::NiPoint3 bottom;  // world
		float3 size;
		float yaw;
	};
	std::vector<Draw> draws;
	for (auto& [id, fire] : tracked) {
		auto ref = fire.ref.get();
		if (!ref || ref->Get3D() != fire.root.get()) {
			SetCardsHidden(fire, false);
			continue;
		}
		// the flame cards' world bound (union of their spheres): the fire's place and size
		RE::NiPoint3 lo{ FLT_MAX, FLT_MAX, FLT_MAX }, hi{ -FLT_MAX, -FLT_MAX, -FLT_MAX };
		for (auto& card : fire.cards) {
			const auto& b = card->worldBound;
			lo = { std::min(lo.x, b.center.x - b.radius), std::min(lo.y, b.center.y - b.radius), std::min(lo.z, b.center.z - b.radius) };
			hi = { std::max(hi.x, b.center.x + b.radius), std::max(hi.y, b.center.y + b.radius), std::max(hi.z, b.center.z + b.radius) };
		}
		const RE::NiPoint3 center = (lo + hi) * 0.5f;
		const float radius = std::max(0.5f * std::max(hi.x - lo.x, hi.y - lo.y), 1.0f);
		const float distance = center.GetDistance(eye);
		if (distance > settings.MaxDistance) {
			SetCardsHidden(fire, false);
			continue;
		}
		const auto& kind = kinds[fire.kind];
		const float scale = radius / std::max(kind.refFlameRadius, 1.0f) * settings.SizeScale;
		Draw d;
		d.fire = &fire;
		d.distance = distance;
		d.size = { kind.sizeUnits.x * scale, kind.sizeUnits.y * scale, kind.sizeUnits.z * scale };
		d.bottom = { center.x + kind.originUnits.x * scale, center.y + kind.originUnits.y * scale, center.z - kind.anchorDrop * radius + kind.originUnits.z * scale };
		d.yaw = ref->GetAngleZ();
		draws.push_back(d);
	}
	std::sort(draws.begin(), draws.end(), [](const Draw& a, const Draw& b) { return a.distance < b.distance; });
	for (size_t i = static_cast<size_t>(settings.MaxFires); i < draws.size(); i++)
		SetCardsHidden(*draws[i].fire, false);
	if (draws.size() > static_cast<size_t>(settings.MaxFires))
		draws.resize(static_cast<size_t>(settings.MaxFires));
	for (auto& d : draws)
		SetCardsHidden(*d.fire, settings.HideFlameCards);
	if (draws.empty())
		return;

	// far to near: each pass blends over the ones behind it
	std::reverse(draws.begin(), draws.end());

	auto context = globals::d3d::context;
	auto renderer = globals::game::renderer;
	auto& main = renderer->GetRuntimeData().renderTargets[RE::RENDER_TARGETS::kMAIN];
	D3D11_TEXTURE2D_DESC mainDesc{};
	main.texture->GetDesc(&mainDesc);
	const float2 dyn = Util::ConvertToDynamic(float2{ static_cast<float>(mainDesc.Width), static_cast<float>(mainDesc.Height) });

	Effects11Util::D3D11FullStateBackup backup;
	backup.Save(context);

	globals::profiler->BeginPass("VolumetricFire");

	D3D11_VIEWPORT viewport{ 0.0f, 0.0f, dyn.x, dyn.y, 0.0f, 1.0f };
	context->RSSetViewports(1, &viewport);
	context->RSSetState(rasterState.get());
	ID3D11RenderTargetView* rtv = main.RTV;
	context->OMSetRenderTargets(1, &rtv, nullptr);
	context->OMSetBlendState(blendState.get(), nullptr, 0xFFFFFFFF);
	context->OMSetDepthStencilState(depthState.get(), 0);
	context->IASetInputLayout(nullptr);
	context->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
	context->IASetVertexBuffers(0, 0, nullptr, nullptr, nullptr);
	context->VSSetShader(fireVS.get(), nullptr, 0);
	context->PSSetShader(firePS.get(), nullptr, 0);
	ID3D11Buffer* frameBuffer = *globals::game::perFrame.get();
	context->PSSetConstantBuffers(12, 1, &frameBuffer);
	ID3D11Buffer* cb = fireCB->CB();
	context->PSSetConstantBuffers(0, 1, &cb);
	ID3D11SamplerState* sampler = volumeSampler.get();
	context->PSSetSamplers(0, 1, &sampler);
	ID3D11ShaderResourceView* depthSRV = Util::GetCurrentSceneDepthSRV(false);

	const Matrix& viewProj = fb.GetCameraViewProj();
	for (auto& d : draws) {
		const auto& kind = kinds[d.fire->kind];
		const double t = clockSeconds + d.fire->phase;
		const uint32_t frame = static_cast<uint32_t>(t * kind.fps) % static_cast<uint32_t>(kind.frames.size());

		FireCB data{};
		const float c = std::cos(d.yaw), s = std::sin(d.yaw);
		data.BoxCenter = { d.bottom.x - eye.x, d.bottom.y - eye.y, d.bottom.z - eye.z, c };
		data.BoxSize = { d.size.x, d.size.y, d.size.z, s };
		// the look's per-cm values stay per source cm: cm of the source volume per game unit at this fire's size
		const float cmPerUnit = kind.resolution.z * kind.voxelCm / std::max(d.size.z, 1.0f);
		data.VolRes = { kind.resolution.x, kind.resolution.y, kind.resolution.z, cmPerUnit };
		data.Screen = { dyn.x, dyn.y, 1.0f / dyn.x, 1.0f / dyn.y };
		for (int i = 0; i < 8; i++)
			data.P[i] = kind.p[i];
		data.P[0].w *= settings.Intensity;
		data.P[6].x = kStepVox[std::clamp(settings.Quality, 0, 2)];
		data.P[6].z = kind.densityPeak;
		data.P[1].x = kind.flamePeak;
		for (size_t i = 0; i < kind.gradient.size(); i++)
			data.Grad[i] = kind.gradient[i];
		data.Misc = { static_cast<float>(kind.gradient.size()), static_cast<float>(frame), settings.ShowBounds ? 1.0f : 0.0f, static_cast<float>(globals::state->frameCount % 64u) };
		fireCB->Update(data);

		// the box's screen rectangle (the whole screen when a corner is behind the camera)
		D3D11_RECT rect{ 0, 0, static_cast<LONG>(dyn.x), static_cast<LONG>(dyn.y) };
		{
			float2 smin{ FLT_MAX, FLT_MAX }, smax{ -FLT_MAX, -FLT_MAX };
			bool behind = false;
			for (int i = 0; i < 8 && !behind; i++) {
				const float lx = ((i & 1) ? 0.5f : -0.5f) * d.size.x, ly = ((i & 2) ? 0.5f : -0.5f) * d.size.y, lz = (i & 4) ? d.size.z : 0.0f;
				const float3 p{ data.BoxCenter.x + c * lx - s * ly, data.BoxCenter.y + s * lx + c * ly, data.BoxCenter.z + lz };
				const float4 h = float4::Transform(float4{ p.x, p.y, p.z, 1.0f }, viewProj.Transpose());
				if (h.w <= 1.0f) {
					behind = true;
					break;
				}
				const float2 ndc{ h.x / h.w, h.y / h.w };
				smin = { std::min(smin.x, ndc.x), std::min(smin.y, ndc.y) };
				smax = { std::max(smax.x, ndc.x), std::max(smax.y, ndc.y) };
			}
			if (!behind) {
				if (smax.x < -1.0f || smin.x > 1.0f || smax.y < -1.0f || smin.y > 1.0f)
					continue;  // off screen
				rect.left = static_cast<LONG>(std::floor((std::clamp(smin.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
				rect.right = static_cast<LONG>(std::ceil((std::clamp(smax.x, -1.0f, 1.0f) * 0.5f + 0.5f) * dyn.x));
				rect.top = static_cast<LONG>(std::floor((0.5f - std::clamp(smax.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
				rect.bottom = static_cast<LONG>(std::ceil((0.5f - std::clamp(smin.y, -1.0f, 1.0f) * 0.5f) * dyn.y));
			}
		}
		context->RSSetScissorRects(1, &rect);

		ID3D11ShaderResourceView* srvs[2]{ depthSRV, kind.frames[frame].get() };
		context->PSSetShaderResources(0, 2, srvs);
		context->Draw(3, 0);
		drawnLastFrame++;
	}

	ID3D11ShaderResourceView* nullSRVs[2]{};
	context->PSSetShaderResources(0, 2, nullSRVs);
	globals::profiler->EndPass();

	backup.Restore(context);
	backup.Release();
}
