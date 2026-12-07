#include "Utils/PathKey.h"

#include <catch2/catch_test_macros.hpp>

using Util::FileSystemPathKey;

TEST_CASE("FileSystemPathKey folds ASCII case and separators", "[pathkey]")
{
	CHECK(FileSystemPathKey(L"files\\Snow.DDS") == FileSystemPathKey(L"Files/snow.dds"));
	CHECK(FileSystemPathKey(L"files//snow.dds") == FileSystemPathKey(L"files/snow.dds"));
	CHECK(FileSystemPathKey(L"files/snow.dds") != FileSystemPathKey(L"files/snow2.dds"));
}

TEST_CASE("FileSystemPathKey folds non-ASCII case like a case-insensitive volume", "[pathkey]")
{
	CHECK(FileSystemPathKey(L"files/\u03A9.dds") == FileSystemPathKey(L"files/\u03C9.dds"));                // Omega
	CHECK(FileSystemPathKey(L"files/\u00C9t\u00E9.dds") == FileSystemPathKey(L"files/\u00E9T\u00C9.dds"));  // Ete
	CHECK(FileSystemPathKey(L"files/\u0416.dds") == FileSystemPathKey(L"files/\u0436.dds"));                // Zhe
	CHECK(FileSystemPathKey(L"files/\u03A9.dds") != FileSystemPathKey(L"files/\u0416.dds"));
	CHECK(FileSystemPathKey(L"files/stra\u00DFe_\u00E9.dds") == FileSystemPathKey(L"files/stra\u00DFe_\u00C9.dds"));  // Sharp s
}

TEST_CASE("FileSystemPathKey is locale-independent", "[pathkey]")
{
	CHECK(FileSystemPathKey(L"files/i.dds") == FileSystemPathKey(L"files/I.dds"));
	CHECK(FileSystemPathKey(L"").empty());
}
