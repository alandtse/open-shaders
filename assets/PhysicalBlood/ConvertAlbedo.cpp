#include <DirectXTex.h>
#include <cstdio>
#include <cstdlib>
int wmain(int argc, wchar_t** argv)
{
	if (argc != 3)
		return 2;
	const auto initialized = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
	if (FAILED(initialized))
		return 1;
	DirectX::ScratchImage image, resized, mips, compressed;
	auto check = [](HRESULT h) {
		if (FAILED(h)) {
			std::printf("HRESULT %08X\n", unsigned(h));
			std::exit(1);
		}
	};
	check(DirectX::LoadFromWICFile(argv[1], DirectX::WIC_FLAGS_FORCE_RGB, nullptr, image));
	check(DirectX::Resize(*image.GetImage(0, 0, 0), 1280, 1280, DirectX::TEX_FILTER_FANT, resized));
	check(DirectX::GenerateMipMaps(*resized.GetImage(0, 0, 0), DirectX::TEX_FILTER_FANT, 7, mips));
	check(DirectX::Compress(mips.GetImages(), mips.GetImageCount(), mips.GetMetadata(), DXGI_FORMAT_BC3_UNORM, DirectX::TEX_COMPRESS_DEFAULT, 0.5f, compressed));
	check(DirectX::SaveToDDSFile(compressed.GetImages(), compressed.GetImageCount(), compressed.GetMetadata(), DirectX::DDS_FLAGS_NONE, argv[2]));
	std::printf("BC3 UNORM 1280x1280, 7 mips, alpha preserved\n");
	CoUninitialize();
}
