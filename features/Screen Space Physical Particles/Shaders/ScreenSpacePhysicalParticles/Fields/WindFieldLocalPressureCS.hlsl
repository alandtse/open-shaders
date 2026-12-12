#include "ScreenSpacePhysicalParticles/Fields/WindFieldSolver.hlsli"
#pragma warning(disable: 4714)

Texture3D<float4> Velocity0 : register(t0);
Texture3D<float4> Velocity1 : register(t1);
Texture3D<float4> Velocity2 : register(t2);
Texture3D<float4> Velocity3 : register(t3);
Texture3D<uint> Occupancy0 : register(t4);
Texture3D<uint> Occupancy1 : register(t5);
Texture3D<uint> Occupancy2 : register(t6);
Texture3D<uint> Occupancy3 : register(t7);
RWTexture3D<float> PressureOutput0 : register(u0);
RWTexture3D<float> PressureOutput1 : register(u1);
RWTexture3D<float> PressureOutput2 : register(u2);
RWTexture3D<float> PressureOutput3 : register(u3);
RWTexture3D<float4> VelocityOutput0 : register(u4);
RWTexture3D<float4> VelocityOutput1 : register(u5);
RWTexture3D<float4> VelocityOutput2 : register(u6);
RWTexture3D<float4> VelocityOutput3 : register(u7);
cbuffer LocalPressureConstants : register(b1)
{
	uint Iterations;
	uint Degree;
	uint2 LocalPadding;
	float4 Coefficients[25];
};
groupshared float LocalPressure[8192];
static uint3 Dimensions;
static uint Cascade = 0;
static const int3 Axis[3] = { int3(1, 0, 0), int3(0, 1, 0), int3(0, 0, 1) };

float3 LoadVelocity(int3 cell)
{
	float3 value = 0;
	if (Cascade == 0)
		value = Velocity0.Load(int4(cell, 0)).xyz;
	else if (Cascade == 1)
		value = Velocity1.Load(int4(cell, 0)).xyz;
	else if (Cascade == 2)
		value = Velocity2.Load(int4(cell, 0)).xyz;
	else
		value = Velocity3.Load(int4(cell, 0)).xyz;
	return value;
}

bool LoadSolid(int3 cell)
{
	bool value = false;
	if (Cascade == 0)
		value = Occupancy0.Load(int4(cell, 0)) != 0;
	else if (Cascade == 1)
		value = Occupancy1.Load(int4(cell, 0)) != 0;
	else if (Cascade == 2)
		value = Occupancy2.Load(int4(cell, 0)) != 0;
	else
		value = Occupancy3.Load(int4(cell, 0)) != 0;
	return value;
}

void StoreCell(uint3 cell, float pressure, float4 velocity)
{
	if (Cascade == 0) {
		PressureOutput0[cell] = pressure;
		VelocityOutput0[cell] = velocity;
	} else if (Cascade == 1) {
		PressureOutput1[cell] = pressure;
		VelocityOutput1[cell] = velocity;
	} else if (Cascade == 2) {
		PressureOutput2[cell] = pressure;
		VelocityOutput2[cell] = velocity;
	} else {
		PressureOutput3[cell] = pressure;
		VelocityOutput3[cell] = velocity;
	}
}

float NeighborSum(uint bank, uint id, uint mask)
{
	float sum = 0;
	int offsets[6] = { 1, -1, (int)Dimensions.x, -(int)Dimensions.x,
		(int)(Dimensions.x * Dimensions.y), -(int)(Dimensions.x * Dimensions.y) };
	[unroll] for (uint n = 0; n < 6; ++n) if (mask & (1u << n)) sum += LocalPressure[bank * 4096 + (uint)((int)id + offsets[n])];
	return sum;
}

struct CellData
{
	uint id;
	uint mask;
	float rhs;
	float inverseDegree;
};

CellData InitializeCell(uint id)
{
	CellData data = { id, 0, 0, 0 };
	LocalPressure[id] = LocalPressure[4096 + id] = 0;
	if (id >= Dimensions.x * Dimensions.y * Dimensions.z)
		return data;
	int3 cell = int3(id % Dimensions.x, (id / Dimensions.x) % Dimensions.y, id / (Dimensions.x * Dimensions.y));
	if (LoadSolid(cell)) {
		data.mask = 1u << 12;
		return data;
	}
	float3 center = LoadVelocity(cell);
	float divergence = 0;
	uint degree = 0;
	[unroll] for (uint n = 0; n < 6; ++n)
	{
		uint axis = n / 2;
		int sign = (n & 1) ? -1 : 1;
		int3 neighbor = cell + sign * Axis[axis];
		bool inside = all(neighbor >= 0) && all(neighbor < (int3)Dimensions);
		bool solid = inside && LoadSolid(neighbor);
		if (solid)
			data.mask |= 1u << (6 + n);
		else {
			++degree;
			if (inside)
				data.mask |= 1u << n;
		}
		float velocity = solid ? -center[axis] : inside ? LoadVelocity(neighbor)[axis] :
		                                                  center[axis];
		divergence += sign * velocity;
	}
	data.inverseDegree = rcp(max((float)degree, 1.0f));
	data.rhs = -divergence * (0.5f * CurrentOrigins[ActiveCascade + Cascade].w) * data.inverseDegree;
	return data;
}

void UpdateCell(uint bank, CellData data, float coefficient, bool polynomial, bool finish)
{
	float average = NeighborSum(bank, data.id, data.mask) * data.inverseDegree;
	float next = polynomial ? (finish ? 1.0f : 2.0f) * average - LocalPressure[(1 - bank) * 4096 + data.id] + coefficient * data.rhs :
	                          lerp(LocalPressure[bank * 4096 + data.id], average + data.rhs, 2.0f / 3.0f);
	LocalPressure[(1 - bank) * 4096 + data.id] = next;
}

void WriteCell(uint bank, CellData data)
{
	uint id = data.id;
	if (id >= Dimensions.x * Dimensions.y * Dimensions.z)
		return;
	uint3 cell = uint3(id % Dimensions.x, (id / Dimensions.x) % Dimensions.y, id / (Dimensions.x * Dimensions.y));
	float pressure = LocalPressure[bank * 4096 + id];
	if (data.mask & (1u << 12)) {
		StoreCell(cell, pressure, float4(0, 0, 0, 1));
		return;
	}
	float3 velocity = LoadVelocity(cell);
	uint offsets[3] = { 1, Dimensions.x, Dimensions.x * Dimensions.y };
	[unroll] for (uint axis = 0; axis < 3; ++axis)
	{
		if (data.mask & (3u << (6 + axis * 2)))
			velocity[axis] = 0;
		else {
			float positive = (data.mask & (1u << (axis * 2))) ? LocalPressure[bank * 4096 + id + offsets[axis]] : 0;
			float negative = (data.mask & (2u << (axis * 2))) ? LocalPressure[bank * 4096 + id - offsets[axis]] : 0;
			velocity[axis] -= (positive - negative) * (0.5f / CurrentOrigins[ActiveCascade + Cascade].w);
		}
	}
	StoreCell(cell, pressure, float4(velocity, 0));
}

void SolveLocal(uint lane, bool polynomial)
{
	if (Cascade == 0)
		Velocity0.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else if (Cascade == 1)
		Velocity1.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else if (Cascade == 2)
		Velocity2.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	else
		Velocity3.GetDimensions(Dimensions.x, Dimensions.y, Dimensions.z);
	if (Dimensions.x * Dimensions.y * Dimensions.z > 4096)
		return;
	CellData a = InitializeCell(lane), b = InitializeCell(lane + 1024);
	CellData c = InitializeCell(lane + 2048), d = InitializeCell(lane + 3072);
	GroupMemoryBarrierWithGroupSync();
	uint bank = 0;
	uint steps = polynomial ? Degree : Iterations;
	for (uint step = 0; step < steps; ++step) {
		uint k = polynomial ? Degree - step : 0;
		float coefficient = Coefficients[k / 4][k % 4];
		UpdateCell(bank, a, coefficient, polynomial, false);
		UpdateCell(bank, b, coefficient, polynomial, false);
		UpdateCell(bank, c, coefficient, polynomial, false);
		UpdateCell(bank, d, coefficient, polynomial, false);
		GroupMemoryBarrierWithGroupSync();
		bank = 1 - bank;
	}
	if (polynomial) {
		UpdateCell(bank, a, Coefficients[0].x, true, true);
		UpdateCell(bank, b, Coefficients[0].x, true, true);
		UpdateCell(bank, c, Coefficients[0].x, true, true);
		UpdateCell(bank, d, Coefficients[0].x, true, true);
		GroupMemoryBarrierWithGroupSync();
		bank = 1 - bank;
	}
	WriteCell(bank, a);
	WriteCell(bank, b);
	WriteCell(bank, c);
	WriteCell(bank, d);
}

[numthreads(1024, 1, 1)] void PolynomialMain(uint lane : SV_GroupIndex, uint3 groupID : SV_GroupID) {
	Cascade = groupID.x;
	SolveLocal(lane, true);
}
