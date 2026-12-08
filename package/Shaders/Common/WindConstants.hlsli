#ifndef WIND_CONSTANTS_HLSLI
#define WIND_CONSTANTS_HLSLI

#define EPSILON_WIND_GEOMETRY 1e-4f   // Minimum linear extent or magnitude for wind geometry
#define EPSILON_WIND_HEIGHT 1e-3f     // Minimum tree/collider height treated as non-degenerate
#define EPSILON_WIND_LENGTH_SQ 1e-6f  // Minimum squared length for wind direction checks
#define EPSILON_WIND_RESPONSE 1e-5f   // Minimum wind response magnitude for stable normalization

#endif  // WIND_CONSTANTS_HLSLI
