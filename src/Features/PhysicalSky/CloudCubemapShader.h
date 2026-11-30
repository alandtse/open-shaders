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

	/**
	 * @brief Whether the cube history misses content a_selected traces: it starts tracing after
	 * a_previous skipped, or moves to a_voxel from a shader that traced no voxel clouds.
	 */
	template <class T>
	bool CloudCubemapHistoryStale(const T* a_previous, const T* a_selected, const T* a_voxel)
	{
		return a_selected && a_selected != a_previous && (!a_previous || a_selected == a_voxel);
	}
}
