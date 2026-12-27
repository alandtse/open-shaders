#pragma once

// Stands in for the plugin PCH when compiling the skin material model into tests.
#include <nlohmann/json.hpp>
using json = nlohmann::json;

namespace RE
{
	class BSShaderProperty;
}
