#include "/Shaders/Common/WindowShadow.hlsli"
#include "/Test/STF/ShaderTestFramework.hlsli"

/// @tags lighting, shadows
[numthreads(1, 1, 1)] void TestWindowShadowOverlappingPanes() {
	float front = WindowShadow::Encode(0.25, false);
	float back = WindowShadow::Encode(0.75, true);
	float entry = max(front, back);
	ASSERT(IsTrue, WindowShadow::Open(entry));
	ASSERT(IsFalse, WindowShadow::ReachesPane(0.1, entry));
	ASSERT(IsFalse, WindowShadow::ReachesPane(0.5, entry));
	ASSERT(IsTrue, WindowShadow::ReachesPane(0.875, entry));
	ASSERT(IsTrue, entry == max(back, front));
	ASSERT(IsFalse, WindowShadow::Open(max(WindowShadow::Encode(0.25, true), WindowShadow::Encode(0.75, false))));
}

	/// @tags lighting, shadows
	[numthreads(1, 1, 1)] void TestWindowShadowFootprintAndDepthRange()
{
	ASSERT(IsFalse, WindowShadow::Open(0.0));
	ASSERT(IsTrue, WindowShadow::ReachesPane(0.0, 0.0));
	ASSERT(IsTrue, WindowShadow::Open(WindowShadow::Encode(0.0, true)));
	ASSERT(IsFalse, WindowShadow::Open(WindowShadow::Encode(1.0, false)));
	ASSERT(IsTrue, WindowShadow::ReachesPane(0.6173, WindowShadow::Encode(0.6173, true)));
	ASSERT(IsFalse, WindowShadow::ReachesPane(0.999, WindowShadow::Encode(1.0, true)));
	float entry = max(WindowShadow::Encode(-0.4, true), WindowShadow::Encode(-0.1, false));
	ASSERT(IsFalse, WindowShadow::Open(entry));
	ASSERT(IsTrue, WindowShadow::ReachesPane(-0.1, entry));
	ASSERT(IsTrue, WindowShadow::ReachesPane(0.0, entry));
	ASSERT(IsFalse, WindowShadow::ReachesPane(-0.2, entry));
}

/// @tags lighting, shadows
[numthreads(1, 1, 1)] void TestWindowShadowPaneCoverage() {
	float glass = WindowShadow::EncodePane(0.4, 0.25, 0.5);
	float lead = WindowShadow::EncodePane(0.4, 0.75, 0.5);
	float trellis = WindowShadow::EncodePane(0.4, 0.25, 0.5, true);
	ASSERT(IsTrue, WindowShadow::KeepCaster(0.2, trellis));
	ASSERT(IsFalse, WindowShadow::KeepCaster(0.2, glass));
	ASSERT(IsFalse, WindowShadow::KeepCaster(0.2, WindowShadow::Encode(0.4, true)));
	ASSERT(IsTrue, WindowShadow::KeepCaster(0.6, glass));
	ASSERT(IsTrue, WindowShadow::EntryDepth(trellis) == WindowShadow::EntryDepth(glass));
	ASSERT(IsTrue, WindowShadow::Coverage(trellis) == WindowShadow::Coverage(glass));
	ASSERT(IsTrue, WindowShadow::Open(glass));
	ASSERT(IsFalse, WindowShadow::Open(lead));
	ASSERT(IsTrue, WindowShadow::Coverage(glass) > 0.7 && WindowShadow::Coverage(glass) < 0.8);
	ASSERT(IsTrue, WindowShadow::Coverage(lead) > 0.2 && WindowShadow::Coverage(lead) < 0.3);
	ASSERT(IsTrue, WindowShadow::EntryDepth(glass) == WindowShadow::EntryDepth(lead));
	ASSERT(IsTrue, WindowShadow::Coverage(WindowShadow::Encode(0.4, true)) == 1.0);
	ASSERT(IsTrue, WindowShadow::Coverage(WindowShadow::EncodePane(0.4, 0, 0)) == 0.0);
	ASSERT(IsTrue, WindowShadow::Coverage(WindowShadow::EncodePane(0.4, 1, 1)) == 0.0);
}
