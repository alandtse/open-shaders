#pragma once
#include "SnowAccumulation.h"
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;
struct ID3D11SamplerState;
namespace SnowTransport
{
	inline constexpr uint32_t kGridWidth = 256u;
	inline constexpr uint32_t kGridCells = kGridWidth * kGridWidth;
	// How close snow must be before any of it can move: maxRange in SnowRedistribution.hlsl plus the spacing of the terrain vertices.
	inline constexpr float kReach = 1750.0f;
	// Roof snow also lies on cliffs and towers above the player.
	inline constexpr float kRoofRise = 8192.0f;
	// Mirrors STChannels in SnowActivity.hlsli.
	inline constexpr uint32_t kChannelCount = 2u;
	inline constexpr uint32_t kCounterWords = kChannelCount * kGridCells;
	// Mirror STGround, STRoof and STLip in SnowTransportLayout.hlsli.
	inline constexpr uint32_t kGroundPayload = 0x53540302u;
	inline constexpr uint32_t kRoofPayload = 0x53540304u;
	inline constexpr uint32_t kLipPayload = 0x53540305u;
	// Mirrors STSkyDriftScalar in SnowTransportLayout.hlsli.
	inline constexpr float kSkyDriftScalar = -2.0f;
	// Mirrors STStormByteMax in SnowTransport.hlsli.
	inline constexpr float kStormByteMax = 255.0f;
	// Mirror STSourceLiftMin and STSourceLiftMax in SnowTransport.hlsli.
	inline constexpr float kSourceLiftMin = 3.0f;
	inline constexpr float kSourceLiftMax = 9.0f;
	// Mirrors minSnowDepth in SnowRedistribution.hlsl.
	inline constexpr float kMinSnowDepth = 1.0f;
	// Mirror the HLSL bindings: TransportData b4, SD_MATERIAL_REGISTER0 t9 through STFine t13, STWrap s2.
	inline constexpr uint32_t kBufferSlot = 4u;
	inline constexpr uint32_t kViewSlot = 9u;
	inline constexpr uint32_t kViewCount = 5u;
	inline constexpr uint32_t kSamplerSlot = 2u;

	/** Both optional packages provide shader includes for transport. */
	[[nodiscard]] bool available();
	/** Whether drift, snowbanks or roof snow can form near the player, which needs wind and captures before any particle exists. */
	[[nodiscard]] bool needed();
	void bind(ID3D11DeviceContext*);
	void bindWind(ID3D11DeviceContext*);
	void snowEventView(ID3D11Buffer*, uint32_t);
	ID3D11ShaderResourceView* redistributionView(uint32_t world);
	void clearRedistribution();
	float bankRounding();
	float bankTransitionBlend();
	float bankShape();
	float shoulderRounding();
	void surveyDraw(ID3D11DeviceContext*, ID3D11Buffer*, float, float);
	void surveyClear();
	void resetElevated();
	void setSnowing(bool);
	void renderParams(uint32_t*, float, float);

	void setup(uint32_t renderClass);
	/** Apply saved settings at the start of the render frame. */
	void configure(const Options& options);
	void tick(float dt);
	void renderer(bool ready);
	/** Publish this frame's snow surface; snowNear tells whether snow may lie on the ground within kReach of the player. */
	void begin(uint32_t world, bool snowNear, float x, float y, int bx, int by, ID3D11ShaderResourceView* blanket,
		ID3D11ShaderResourceView* fine, ID3D11ShaderResourceView* land, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b,
		ID3D11ShaderResourceView* topology, ID3D11SamplerState* sampler);
}
