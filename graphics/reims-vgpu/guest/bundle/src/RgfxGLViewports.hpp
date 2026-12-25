// SPDX-License-Identifier: GPL-2.0-or-later OR LGPL-3.0-or-later

#pragma once

#import <Metal/Metal.h>
#include <vector>

// Keep the caller's values so switching depth conventions never compounds a conversion.
struct RgfxGLViewports {
	bool single = false;
	MTLViewport scalar{};
	std::vector<MTLViewport> array;

	void set(MTLViewport viewport)
	{
		single = true;
		scalar = viewport;
		array.clear();
	}

	void set(const MTLViewport *viewports, size_t count)
	{
		single = false;
		array.clear();
		if (count)
			array.assign(viewports, viewports + count);
	}

	MTLViewport at(size_t i, bool glDepth) const
	{
		MTLViewport v = single ? scalar : array[i];
		// The supplied near value is GL window depth at z=0. Metal starts at GL z=-1.
		if (glDepth)
			v.znear = 2 * v.znear - v.zfar;
		return v;
	}
};
