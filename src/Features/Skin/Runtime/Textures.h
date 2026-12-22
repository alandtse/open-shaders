#pragma once

namespace SkinTextures
{
	struct Resource
	{
		winrt::com_ptr<ID3D11ShaderResourceView> view;
		uint64_t fingerprint = 0;
		bool reconstructNormal = false;
		bool grayscale = false;   ///< A height or mask painted in grey, not a normal map.
		bool legacyOnly = false;  ///< A format that loads only as an auto-found file.
		bool srgb = false;        ///< Tagged sRGB in the file; sampled as linear.
		std::string error;
	};
	/// With `a_legacy`, a missing or placeholder-sized file yields an empty resource without an error, and
	/// old formats are accepted (single-channel ones for `_wet` files only). No fingerprint is taken.
	Resource Load(const std::string& a_path, bool a_legacy = false);
	/// Decodes and validates a DDS once, returning its source format (UNKNOWN for an empty path).
	DXGI_FORMAT Validate(const std::string& a_path);
}
