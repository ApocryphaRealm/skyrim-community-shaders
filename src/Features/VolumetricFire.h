#pragma once

#include "Buffer.h"
#include "Feature.h"

/**
 * @brief Volumetric Fire: nearby fires drawn as ray-marched, animated 3D volumes instead of flat flame cards.
 *
 * A fire kind is a baked, looping volume (one BC7 3D texture per frame: flames, temperature and smoke density) plus a json
 * of its size, frame rate and look, under Data\Shaders\VolumetricFire\<Kind>\. Each frame the loaded references whose
 * model matches a kind are found near the camera; their flame cards (effect-shader geometry with the kind's flame texture)
 * are hidden while the volume draws in their place, and shown again beyond the draw distance, so distant fires keep the
 * mesh's own flames. The volumes are marched after the deferred composite, against the scene depth, and blended into the
 * HDR main target (emission added, the scene behind dimmed by the smoke) before upscaling and post-processing.
 */
struct VolumetricFire : Feature
{
	virtual inline std::string GetName() override { return "Volumetric Fire"; }
	virtual std::string GetDisplayName() override { return T("feature.volumetric_fire.name", "Volumetric Fire"); }
	virtual inline std::string GetShortName() override { return "VolumetricFire"; }
	virtual std::string_view GetCategory() const override { return FeatureCategories::kLighting; }
	virtual std::pair<std::string, std::vector<std::string>> GetFeatureSummary() override
	{
		return {
			T("feature.volumetric_fire.description", "Draws nearby fires as animated, ray-marched volumes of flame and smoke instead of flat flame cards."),
			{ T("feature.volumetric_fire.key_feature_1", "Baked fire simulations played as looping 3D volumes"),
				T("feature.volumetric_fire.key_feature_2", "Flame colour from temperature, self-shadowed smoke lit by the flames"),
				T("feature.volumetric_fire.key_feature_3", "Distant fires keep their mesh flames") }
		};
	}

	virtual void RestoreDefaultSettings() override;
	virtual void LoadSettings(json& o_json) override;
	virtual void SaveSettings(json& o_json) override;
	virtual void DrawSettings() override;
	virtual bool HasDebugSection() const override { return true; }
	virtual void DrawDebugSection() override;

	virtual void SetupResources() override;
	virtual void ClearShaderCache() override;
	virtual void GameReset() override;

	/** @brief Finds the fires, hides their flame cards and draws their volumes; called after the deferred composite. */
	void DrawFires();

	struct Settings
	{
		bool Enabled = true;
		float MaxDistance = 2500.0f;  // game units: fires beyond this keep their mesh flames
		int Quality = 1;              // 0 low, 1 medium, 2 high: the march step
		int MaxFires = 8;             // the nearest fires drawn
		float Intensity = 1.0f;       // emission gain (all kinds)
		float SizeScale = 1.0f;       // the volume's size against the flame cards it replaces
		bool HideFlameCards = true;   // hide the replaced flame cards while the volume draws
		bool ShowBounds = false;      // debug: tint the volume's box
	} settings;

	// one fire kind: its frames and look, from Data\Shaders\VolumetricFire\<Kind>\<Kind>.json
	struct Kind
	{
		std::string name;
		std::vector<winrt::com_ptr<ID3D11ShaderResourceView>> frames;
		float fps = 60.0f;
		float3 sizeUnits = { 220.0f, 220.0f, 370.0f };  // box size at scale 1 (game units)
		float3 originUnits = { 0.0f, 0.0f, 0.0f };      // box bottom-centre offset from the anchor (game units, at scale 1)
		float refFlameRadius = 50.0f;                    // the flame cards' bound radius that maps to scale 1
		float anchorDrop = 0.8f;                         // anchor = card bound centre - anchorDrop x radius (z)
		float3 resolution = { 64.0f, 64.0f, 128.0f };
		float flamePeak = 1.0f, densityPeak = 1.0f;
		float voxelCm = 1.0f;                            // the source voxel (cm): the look's per-cm values
		std::vector<std::string> models;                 // model path substrings (lower case) that are this kind
		std::vector<std::string> flameTextures;          // effect-shader source texture substrings = the flame cards
		std::vector<float4> gradient;                    // t, linear rgb
		float4 p[8]{};                                   // the look, packed as the shader's P0..P7
	};

	struct alignas(16) FireCB
	{
		float4 BoxCenter;     // xyz camera-relative bottom-centre of the box, w = yaw cos
		float4 BoxSize;       // xyz size (game units), w = yaw sin
		float4 VolRes;        // xyz voxels, w = source cm per game unit (at this fire's scale)
		float4 Screen;        // xy dynamic-resolution size, zw 1 / that
		float4 P[8];
		float4 Grad[16];
		float4 Misc;          // x gradient stops, y frame index (debug), z show bounds, w noise frame
	};
	STATIC_ASSERT_ALIGNAS_16(FireCB);

	// a fire reference found near the camera
	struct Tracked
	{
		RE::ObjectRefHandle ref;
		RE::NiPointer<RE::NiAVObject> root;              // the reference's 3D when found (a new 3D = found again)
		std::vector<RE::NiPointer<RE::NiAVObject>> cards;
		uint32_t kind = 0;
		float phase = 0.0f;                              // seconds: each fire starts at its own point of the loop
		bool hidden = false;
		bool seen = false;
	};

	std::vector<Kind> kinds;
	std::unordered_map<RE::FormID, Tracked> tracked;      // by reference FormID
	std::unordered_map<RE::FormID, int> baseKind;         // base form -> kind index, -1 = not a fire
	uint32_t scanCountdown = 0;
	double clockSeconds = 0.0;
	int drawnLastFrame = 0;
	bool kindsLoaded = false;

	eastl::unique_ptr<ConstantBuffer> fireCB = nullptr;
	winrt::com_ptr<ID3D11VertexShader> fireVS = nullptr;
	winrt::com_ptr<ID3D11PixelShader> firePS = nullptr;
	winrt::com_ptr<ID3D11SamplerState> volumeSampler = nullptr;
	winrt::com_ptr<ID3D11BlendState> blendState = nullptr;
	winrt::com_ptr<ID3D11RasterizerState> rasterState = nullptr;
	winrt::com_ptr<ID3D11DepthStencilState> depthState = nullptr;

private:
	void LoadKinds();
	void CompileShaders();
	void ScanFires();
	void SetCardsHidden(Tracked& a_fire, bool a_hidden);
	void UnhideAll();
	int KindOfBase(RE::TESBoundObject* a_base);
};
