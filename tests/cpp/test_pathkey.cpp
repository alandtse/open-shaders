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
	CHECK(FileSystemPathKey(L"files/Ω.dds") == FileSystemPathKey(L"files/ω.dds"));      // Omega
	CHECK(FileSystemPathKey(L"files/Été.dds") == FileSystemPathKey(L"files/éTÉ.dds"));  // Ete
	CHECK(FileSystemPathKey(L"files/Ж.dds") == FileSystemPathKey(L"files/ж.dds"));      // Zhe
	CHECK(FileSystemPathKey(L"files/Ω.dds") != FileSystemPathKey(L"files/Ж.dds"));
	CHECK(FileSystemPathKey(L"files/straße_é.dds") == FileSystemPathKey(L"files/straße_É.dds"));  // Sharp s
}

TEST_CASE("FileSystemPathKey is locale-independent", "[pathkey]")
{
	CHECK(FileSystemPathKey(L"files/i.dds") == FileSystemPathKey(L"files/I.dds"));
	CHECK(FileSystemPathKey(L"").empty());
}
