#include "Features/Effects11/IniSerialization.h"
#include "Features/Effects11/SettingValueParser.h"

#include <catch2/catch_test_macros.hpp>

#include <filesystem>
#include <fstream>

TEST_CASE("Effects11 accepts finite preset values", "[effects11]")
{
	float value = 0.0f;
	REQUIRE(Effects11Settings::TryParseFloat("  -1.25e2 \t", value));
	REQUIRE(value == -125.0f);
	REQUIRE(Effects11Settings::TryParseFloat("0", value));
	REQUIRE(value == 0.0f);
}

TEST_CASE("Effects11 accepts HLSL float literal suffixes", "[effects11]")
{
	float value = 0.0f;
	REQUIRE(Effects11Settings::TryParseHlslFloat("0.5f", value));
	REQUIRE(value == 0.5f);
	REQUIRE(Effects11Settings::TryParseHlslFloat(" 2.0F ", value));
	REQUIRE(value == 2.0f);
	REQUIRE(Effects11Settings::TryParseHlslFloat("3", value));
	REQUIRE(value == 3.0f);
}

TEST_CASE("Effects11 still rejects non-finite values with an HLSL suffix", "[effects11]")
{
	for (const auto* text : { "f", "inf", "nanf", "1e100f", "0.5ff" }) {
		CAPTURE(text);
		float value = 7.0f;
		REQUIRE_FALSE(Effects11Settings::TryParseHlslFloat(text, value));
		REQUIRE(value == 7.0f);
	}
}

TEST_CASE("Effects11 writes whole numbers as HLSL floats", "[effects11]")
{
	REQUIRE(Effects11Settings::ToHlslFloatLiteral(Effects11Util::Ini::FormatFloat(2.0f)) == "2.0");
	REQUIRE(Effects11Settings::ToHlslFloatLiteral("-3") == "-3.0");
	for (const auto* text : { "2.0", "0.5f", "1e+20", "1e-08", "0x10", "SOME_MACRO", "", "2 * 3" }) {
		CAPTURE(text);
		REQUIRE(Effects11Settings::ToHlslFloatLiteral(text) == text);
	}
}

TEST_CASE("Effects11 keeps defaults for malformed preset values", "[effects11]")
{
	for (const auto* text : { "", " ", "nan", "-nan", "inf", "-infinity", "1e100", "3.0junk", "2,3" }) {
		CAPTURE(text);
		float value = 7.0f;
		REQUIRE_FALSE(Effects11Settings::TryParseFloat(text, value));
		REQUIRE(value == 7.0f);
	}
}

TEST_CASE("Effects11 INI floats retain small values and precision", "[effects11]")
{
	for (const float original : { 1.0e-8f, -1.2345678f, 1.0e20f, 0.0f }) {
		const auto serialized = Effects11Util::Ini::FormatFloat(original);
		CAPTURE(original, serialized);
		float restored = 0.0f;
		REQUIRE(Effects11Settings::TryParseFloat(serialized, restored));
		REQUIRE(restored == original);
	}
}

TEST_CASE("Effects11 INI vectors retain component precision", "[effects11]")
{
	const float values[]{ 1.0e-8f, -1.25f, 1.2345678f };
	REQUIRE(Effects11Util::Ini::FormatFloatList(values) == "1e-08, -1.25, 1.2345678");
}

TEST_CASE("Effects11 section reader finds what GetPrivateProfileString finds", "[effects11]")
{
	const auto path = std::filesystem::temp_directory_path() / std::format("os_sections_{}.ini", GetCurrentProcessId());
	{
		std::ofstream file(path, std::ios::binary);
		file << "[First]\r\nPlain=1.5\r\n  Spaced  =  2 , 3 \r\nQUOTED=\"a b\"\r\nSingle='c'\r\nEmpty=\r\nTwice=1\r\nTwice=2\r\n"
		     << ";Comment=1\r\nInline=4 ; note\r\nNoValue\r\nEquals=a=b\r\nHalf=\"open\r\n\r\n[ Second ]\r\nPlain=7\r\n[first]\r\nPlain=9\r\nLate=1\r\n[Long]\r\n";
		for (int i = 0; i < 4000; ++i)
			file << "Key" << i << "=value " << i << "\r\n";
	}
	Effects11Util::Ini::SectionReader reader(path.string());
	for (const auto* section : { "First", "FIRST", "Second", " Second ", "Long", "Missing" }) {
		for (const auto* key : { "Plain", "plain", "Spaced", " Spaced ", "Quoted", "Single", "Empty", "Twice", ";Comment", "Comment", "Inline", "NoValue", "Equals", "Half", "Late", "Key0", "Key3999", "Missing" }) {
			CAPTURE(section, key);
			char expected[256]{};
			GetPrivateProfileStringA(section, key, "", expected, sizeof(expected), path.string().c_str());
			const auto* value = reader.Find(section, key);
			REQUIRE((value ? *value : std::string{}) == expected);
			GetPrivateProfileStringA(section, key, "missing", expected, sizeof(expected), path.string().c_str());
			REQUIRE(reader.Contains(section, key) == (std::string_view(expected) != "missing"));
		}
	}
	std::filesystem::remove(path);
}
