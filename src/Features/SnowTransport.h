#pragma once
#include "SnowAccumulation.h"
#include <cstdint>

struct ID3D11DeviceContext;
struct ID3D11Buffer;
struct ID3D11ShaderResourceView;
struct ID3D11SamplerState;
namespace SnowTransport
{
	// Six payload buckets and two wind layers precede the per-cell launch and impact counts.
	inline constexpr uint32_t kTraceWords = 6u * 16u + 2u * 8u;
	inline constexpr uint32_t kGridCells = 256u * 256u;
	inline constexpr uint32_t kCounterWords = kTraceWords + 2u * kGridCells;

	/** Both optional packages provide shader includes for transport. */
	[[nodiscard]] bool available();
	void bind(ID3D11DeviceContext*, bool, bool);
	void bindWind(ID3D11DeviceContext*);
	void snowEventView(ID3D11Buffer*, uint32_t);
	void receive(const uint32_t*);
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
	void drew();
	void renderParams(uint32_t*, float, float);

	void setup(uint32_t renderClass);
	/** Apply saved settings at the start of the render frame. */
	void configure(const Options& options);
	/** Draw the session-only tools on the developer diagnostics page. */
	void drawDiagnostics();
	void tick(float dt);
	void renderer(bool ready);
	void begin(uint32_t world, float x, float y, int bx, int by, ID3D11ShaderResourceView* blanket,
		ID3D11ShaderResourceView* fine, ID3D11ShaderResourceView* a, ID3D11ShaderResourceView* b,
		ID3D11ShaderResourceView* topology, ID3D11SamplerState* sampler);
}
