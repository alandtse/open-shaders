#include <catch2/catch_test_macros.hpp>

#include "I18n/TranslationFields.h"

using I18nFields::ReadsOnlyEnglish;

TEST_CASE("A translation reads only the fields its English text passes", "[i18n]")
{
	SECTION("a field the English does not pass")
	{
		CHECK_FALSE(ReadsOnlyEnglish("Heute Nacht: {strength}, {preset}", "Tonight"));
		CHECK_FALSE(ReadsOnlyEnglish("{} von {}", "{} files"));
		CHECK_FALSE(ReadsOnlyEnglish("{nom} supprimé", "{name} deleted"));
	}
	SECTION("the same fields, moved or left out")
	{
		CHECK(ReadsOnlyEnglish("Heute Nacht", "Tonight"));
		CHECK(ReadsOnlyEnglish("{b} vor {a}", "{a} before {b}"));
		CHECK(ReadsOnlyEnglish("Dateien", "{} files"));
		CHECK(ReadsOnlyEnglish("{:.1f} % effizient / {:.1f} % Abstand", "{:.1f}% efficient / {:.1f}% gap"));
	}
	SECTION("another specification would read another type")
	{
		CHECK_FALSE(ReadsOnlyEnglish("{:d} %", "{:.1f}%"));
	}
	SECTION("a brace without its partner")
	{
		CHECK_FALSE(ReadsOnlyEnglish("{} Dateien {", "{} files"));
		CHECK_FALSE(ReadsOnlyEnglish("} Dateien", "{} files"));
		CHECK(ReadsOnlyEnglish("nur Text {", "only text"));
	}
	SECTION("doubled braces are text")
	{
		CHECK(ReadsOnlyEnglish("{{}} {}", "{} files"));
		CHECK(ReadsOnlyEnglish("{{a}} Dateien", "{{a}} files"));
	}
	SECTION("doubled braces where only std::format would undo them")
	{
		CHECK_FALSE(ReadsOnlyEnglish("{{nom}} supprimé", "{name} deleted"));
		CHECK_FALSE(ReadsOnlyEnglish("{{name}} supprimé", "{name} deleted"));
		CHECK_FALSE(ReadsOnlyEnglish("Heute Nacht: {{strength}}", "Tonight"));
	}
}
