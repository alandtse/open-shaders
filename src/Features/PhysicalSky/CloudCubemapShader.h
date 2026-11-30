#pragma once

namespace PhysicalSkyShaders
{
	/**
	 * @brief The cloud reflection shader to trace with: a_voxel with voxel clouds, a_volcanic when only
	 * volcanic storms are active, else a_full. A variant still compiling yields to the next one.
	 * @return Null while none that fits has compiled.
	 */
	template <class T>
	T* SelectCloudCubemapShader(bool a_voxelActive, bool a_volcanicOnly, T* a_voxel, T* a_volcanic, T* a_full)
	{
		if (a_voxelActive && a_voxel)
			return a_voxel;
		if (a_volcanicOnly && a_volcanic)
			return a_volcanic;
		return a_full;
	}
}
