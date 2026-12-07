#ifndef PHYSICAL_SKY_PERIODIC_GRID
#define PHYSICAL_SKY_PERIODIC_GRID

uint WrapPeriodicCell(int cell, uint period)
{
	// Mirror negative cells around -1 so the remainder stays unsigned on both sides of zero.
	const uint remainder = asuint(cell < 0 ? ~cell : cell) % period;
	return cell < 0 ? period - 1u - remainder : remainder;
}

uint2 WrapPeriodicCell(int2 cell, uint2 period)
{
	return uint2(WrapPeriodicCell(cell.x, period.x), WrapPeriodicCell(cell.y, period.y));
}

uint3 WrapPeriodicCell(int3 cell, uint3 period)
{
	return uint3(WrapPeriodicCell(cell.xy, period.xy), WrapPeriodicCell(cell.z, period.z));
}

#endif
