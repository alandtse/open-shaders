#pragma once

#include <string_view>

namespace DX12
{
	inline constexpr std::string_view kRejectDynamicTriShape = "dynamic triangle shape";
	inline constexpr std::string_view kRejectUnsupportedGeometryType = "unsupported geometry type";
	inline constexpr std::string_view kRejectSkinnedGeometry = "skinned geometry";
	inline constexpr std::string_view kRejectUnsupportedAlphaMaterial = "unsupported alpha material";
	inline constexpr std::string_view kRejectAlphaBlendedGeometry = "alpha-blended geometry (not binary coverage)";
	inline constexpr std::string_view kRejectMissingCpuMesh = "missing CPU mesh buffers";
	inline constexpr std::string_view kRejectInvalidVertexDescriptor = "invalid vertex descriptor or counts";
	inline constexpr std::string_view kRejectInvalidLodSlice = "invalid LOD index slice";
	inline constexpr std::string_view kRejectSceneGraphDepth = "scene graph depth limit exceeded";
	inline constexpr std::string_view kRejectControlledSubtree = "controlled scene subtree";
	inline constexpr std::string_view kRejectInvalidNifTransform = "invalid NIF transform";
	inline constexpr std::string_view kRejectUnsupportedMeshCounts = "unsupported mesh counts";
	inline constexpr std::string_view kRejectInvalidDecodedMesh = "invalid decoded mesh data";
	inline constexpr std::string_view kRejectUnresolvedBase = "unresolved base record";
	inline constexpr std::string_view kRejectInvalidPlacement = "invalid placement";
	inline constexpr std::string_view kRejectUnsupportedModeledRecord = "unsupported modeled record";
	inline constexpr std::string_view kRejectRuntimeDependentPlacement = "runtime-dependent placement";
	inline constexpr std::string_view kRejectMissingMeshPath = "missing mesh path";
	inline constexpr std::string_view kRejectTileLightCapacity = "tile light capacity";
	inline constexpr std::string_view kRejectInvalidPlacedBounds = "invalid placed bounds";
	inline constexpr std::string_view kRejectDuplicateShapeIdentity = "duplicate shape identity";
	inline constexpr std::string_view kRejectMissingCapturedMesh = "missing captured mesh";
	inline constexpr std::string_view kRejectNifUnavailable = "NIF unavailable or unsupported";
	inline constexpr std::string_view kRejectNoOpaqueTriangles = "no supported opaque rigid triangles";
	inline constexpr std::string_view kRejectInvalidAlphaPlacement = "invalid alpha placement";
	inline constexpr std::string_view kRejectOther = "other";

	inline constexpr std::string_view kFailureSystemMemoryBudgetDeferred = "System memory budget deferred";
	inline constexpr std::string_view kFailureSystemMemoryAllocationDeferred = "System memory allocation deferred";
	inline constexpr std::string_view kFailureUnknown = "Unknown scene preparation failure";
	inline constexpr std::string_view kFailureGeometryBytesOverflow = "Prepared geometry byte count overflow";
	inline constexpr std::string_view kFailureReusedInteriorFormat = "Reused interior: {} extracted; {} scope-level rejection events (not tile-local)";
	inline constexpr std::string_view kFailureCaptureMemoryBudgetDeferred = "System memory budget deferred during capture";
	inline constexpr std::string_view kFailureDecodeMemoryAllocationDeferred = "System memory allocation deferred during decode";
	inline constexpr std::string_view kFailureDecodeFailed = "Scene mesh decode batch failed";
	inline constexpr std::string_view kFailurePrepareContinuationUnavailable = "Scene preparation continuation unavailable";
	inline constexpr std::string_view kFailureCanceledByScene = "Preparation canceled by scene change";
	inline constexpr std::string_view kFailureModelAcquisitionUnavailable = "Scene model acquisition continuation unavailable";
	inline constexpr std::string_view kFailureModelPlacementUnavailable = "Scene model placement continuation unavailable";
	inline constexpr std::string_view kFailureModelIntegrationUnavailable = "Scene model integration continuation unavailable";
	inline constexpr std::string_view kFailureRequestSummaryFormat = "Request: {} eligible shapes, {} extracted; {} tile-local rejection events, {} unlocalized, {} rejected lights; enumeration complete: {}";
	inline constexpr std::string_view kFailureInteriorIncomplete = "Whole-interior enumeration incomplete";
	inline constexpr std::string_view kEnumerationCompleteYes = "yes";
	inline constexpr std::string_view kEnumerationCompleteNo = "no";

	const char* LocalizePrepText(std::string_view english);
}
