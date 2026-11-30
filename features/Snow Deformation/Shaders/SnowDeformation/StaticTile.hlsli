#ifndef SD_STATIC_TILE
#define SD_STATIC_TILE
#define SD_STATIC_TILE_SIZE 32
#define SD_STATIC_TILE_COUNT 32
#define SD_STATIC_FIELD_SIZE 1024
int2 SDStaticTileOrigin(float2 origin, float cell)
{
    return int2(round(origin / (cell * SD_STATIC_TILE_SIZE)));
}
int2 SDStaticTileSlot(int2 worldTile)
{
    return worldTile & (SD_STATIC_TILE_COUNT - 1);
}
bool SDStaticTileInWindow(int2 tile, int2 origin)
{
    int2 local = tile - origin;
    return all(local >= 0) && all(local < SD_STATIC_TILE_COUNT);
}
#endif
