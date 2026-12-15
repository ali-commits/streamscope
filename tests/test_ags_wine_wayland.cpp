// SPDX-License-Identifier: MIT
#include "../src/ags_wine_wayland.hpp"
#include <cassert>
int main()
{
	using namespace ags_wine_wayland;

	// Xwayland never sees the viewporter; native clients see everything.
	assert(!expose_global("wp_viewporter", true));
	assert(expose_global("wp_viewporter", false));
	assert(!expose_global("wl_subcompositor", true));
	assert(expose_global("wl_subcompositor", false));
	assert(expose_global("wl_output", true));

	// The first committed subsurface becomes the content.
	assert(takes_content({ 1920, 1080 }, false, {}));
	// A buffer-less or empty subsurface never does.
	assert(!takes_content({ 0, 1080 }, false, {}));
	// A small child window does not replace the game's surface.
	assert(!takes_content({ 320, 200 }, true, { 1920, 1080 }));
	// The same size does not flip.
	assert(!takes_content({ 1920, 1080 }, true, { 1920, 1080 }));
	// A larger one takes over.
	assert(takes_content({ 2560, 1440 }, true, { 1920, 1080 }));
	// No overflow at large sizes.
	assert(takes_content({ 70000, 70000 }, true, { 65000, 70000 }));
	// The game's swapchain wins over a same-size or larger overlay, and keeps the content.
	assert(takes_content({ 1920, 1080, true }, true, { 1920, 1080 }));
	assert(takes_content({ 1280, 720, true }, true, { 1920, 1080 }));
	assert(!takes_content({ 2560, 1440 }, true, { 1920, 1080, true }));

	// Toplevel commits show only without a content surface.
	assert(!drop_toplevel_commit(false, false));
	assert(drop_toplevel_commit(true, false));
	assert(!drop_toplevel_commit(true, true));

	// Fullscreen and maximized fill the nested size, a normal window picks its own.
	assert((toplevel_size(true, 1920, 1080) == Size{ 1920, 1080 }));
	assert((toplevel_size(false, 1920, 1080) == Size{}));
	assert((toplevel_size(true, 0, 0) == Size{}));

	// A 1280x720 buffer scaled to 1920x1080 at the toplevel origin: output 1920 at scale 2/3
	// gives buffer 1280, which is toplevel 1920.
	{
		PointerMapping m = buffer_to_toplevel({ 2.0f / 3.0f, 2.0f / 3.0f, 0.0f, 0.0f }, { 0, 0, 1920, 1080, 1280, 720 });
		assert((1920.0f + m.flOffsetX) * m.flScaleX > 1919.9f && (1920.0f + m.flOffsetX) * m.flScaleX < 1920.1f);
	}
	// A 1:1 client area at (10, 30): output 0 is toplevel (10, 30).
	{
		PointerMapping m = buffer_to_toplevel({ 1.0f, 1.0f, 0.0f, 0.0f }, { 10, 30, 800, 600, 800, 600 });
		assert((0.0f + m.flOffsetX) * m.flScaleX == 10.0f);
		assert((0.0f + m.flOffsetY) * m.flScaleY == 30.0f);
	}
	// No content: the mapping is unchanged.
	{
		PointerMapping m = buffer_to_toplevel({ 0.5f, 0.5f, 3.0f, 4.0f }, {});
		assert(m.flScaleX == 0.5f && m.flOffsetY == 4.0f);
	}

	// The cursor at toplevel 1920 is buffer 1280; at the client origin it is buffer 0.
	assert(toplevel_to_buffer(1920, 0, 1920, 1280) == 1280);
	assert(toplevel_to_buffer(10, 10, 800, 800) == 0);
	assert(toplevel_to_buffer(5, 0, 0, 0) == 5);
}
