// SPDX-License-Identifier: MIT
#include "../src/ags_wine_wayland.hpp"
#include <cassert>
#include <cmath>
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
	assert(takes_content({ 1920, 1080, 1 }, true, { 1920, 1080 }));
	assert(takes_content({ 1280, 720, 1 }, true, { 1920, 1080 }));
	assert(!takes_content({ 2560, 1440 }, true, { 1920, 1080, 1 }));
	// A second client surface with a newer swapchain takes the content from the first while
	// that one stays attached; the older one never takes it back, whatever the sizes.
	assert(takes_content({ 1920, 1080, 2 }, true, { 1920, 1080, 1 }));
	assert(!takes_content({ 1920, 1080, 1 }, true, { 1920, 1080, 2 }));
	assert(!takes_content({ 2560, 1440, 1 }, true, { 1920, 1080, 2 }));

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

	// Source boxes: none is the whole buffer, fractions widen to whole pixels, all clamp.
	assert((source_pixels(0, 0, 0, 0, 800, 600) == Box{ 0, 0, 800, 600 }));
	assert((source_pixels(10, 20, 300, 200, 800, 600) == Box{ 10, 20, 300, 200 }));
	assert((source_pixels(10.5, 20.25, 300, 200, 800, 600) == Box{ 10, 20, 301, 201 }));
	assert((source_pixels(-5, -5, 900, 900, 800, 600) == Box{ 0, 0, 800, 600 }));
	assert((source_pixels(900, 0, 10, 10, 800, 600) == Box{ 0, 0, 800, 600 }));

	// A game: the toplevel's black GDI picture under an opaque client covering it shows the
	// client alone.
	const Box toplevel{ 0, 0, 1920, 1080 };
	{
		std::vector<TreeSurface> tree{ { toplevel, false }, { toplevel, true } };
		auto visible = visible_surfaces(tree);
		assert((visible == std::vector<size_t>{ 1 }));
		assert(content_only(tree, visible, 1, toplevel));
	}
	// Only the toplevel (no subsurfaces) is the content alone.
	{
		std::vector<TreeSurface> tree{ { toplevel, false } };
		assert(content_only(tree, visible_surfaces(tree), 0, toplevel));
	}
	// A client with alpha over the toplevel shows both.
	{
		std::vector<TreeSurface> tree{ { toplevel, false }, { toplevel, false } };
		auto visible = visible_surfaces(tree);
		assert((visible == std::vector<size_t>{ 0, 1 }));
		assert(!content_only(tree, visible, 1, toplevel));
	}
	// A launcher: a child picture in part of an opaque GDI toplevel shows both.
	{
		std::vector<TreeSurface> tree{ { toplevel, true }, { { 100, 100, 640, 360 }, true } };
		auto visible = visible_surfaces(tree);
		assert((visible == std::vector<size_t>{ 0, 1 }));
		assert(!content_only(tree, visible, 1, toplevel));
	}
	// A content below an opaque toplevel (no punch-through) is hidden; the toplevel shows.
	{
		std::vector<TreeSurface> tree{ { toplevel, true }, { toplevel, true } };
		auto visible = visible_surfaces(tree);
		assert((visible == std::vector<size_t>{ 1 }));
		std::vector<TreeSurface> under{ { toplevel, true }, { toplevel, true } };
		assert(!content_only(under, visible, 0, toplevel));
	}
	// A popup over a fullscreen game shows both.
	{
		std::vector<TreeSurface> tree{ { toplevel, false }, { toplevel, true }, { { 800, 400, 320, 200 }, false } };
		auto visible = visible_surfaces(tree);
		assert((visible == std::vector<size_t>{ 1, 2 }));
		assert(!content_only(tree, visible, 1, toplevel));
	}
	// A content smaller than the toplevel is not the content alone.
	{
		std::vector<TreeSurface> tree{ { { 0, 0, 1280, 720 }, true } };
		assert(!content_only(tree, visible_surfaces(tree), 0, toplevel));
	}
	// Nothing visible paints as before.
	assert(content_only({}, {}, 0, toplevel));

	// A launcher in a 1:1 follow window: Wine's GDI buffer (852x526) is larger than the window
	// (792x447) and cropped by its viewport. Drawn whole and fitted by the buffer it filled 93%
	// x 85% of the window; as a layer its source box fills the window edge to edge.
	{
		const Box window{ 0, 0, 792, 447 };
		const Box crop = source_pixels(0, 0, 792, 447, 852, 526);
		assert(!content_fills(crop, 852, 526, window, true));
		assert(!content_fills(crop, 852, 526, window, false));
		std::vector<TreeSurface> tree{ { window, false } };
		assert(!content_only(tree, visible_surfaces(tree), 0, window, false));
		const PointerMapping m = place_surface({ 1.0f, 1.0f, 0.0f, 0.0f }, window, crop.nX, crop.nY, crop.nWidth, crop.nHeight);
		assert(m.flScaleX == 1.0f && m.flScaleY == 1.0f && m.flOffsetX == 0.0f && m.flOffsetY == 0.0f);
		// The output's last pixel samples the picture's last texel, not the buffer's.
		assert(int((791 + m.flOffsetX) * m.flScaleX) == 791 && int((446 + m.flOffsetY) * m.flScaleY) == 446);
	}
	// A buffer scaled by its viewport (1188x670 shown at 792x447): in a 1:1 follow window nothing
	// rescales the content alone, so it is a layer drawn at the window's size.
	{
		const Box window{ 0, 0, 792, 447 };
		const Box whole = source_pixels(0, 0, 0, 0, 1188, 670);
		assert(!content_fills(whole, 1188, 670, window, true));
		const PointerMapping m = place_surface({ 1.0f, 1.0f, 0.0f, 0.0f }, window, 0, 0, 1188, 670);
		assert(m.flScaleX == 1.5f && std::abs(m.flScaleY - 670.0f / 447.0f) < 1e-6f);
	}
	// The fast path stays: a buffer the window's own size, or a fullscreen game whose smaller
	// swapchain a viewport scales up (fitted to the output like an X11 game).
	assert(content_fills(source_pixels(0, 0, 0, 0, 792, 447), 792, 447, { 0, 0, 792, 447 }, true));
	assert(content_fills(source_pixels(0, 0, 0, 0, 1280, 720), 1280, 720, toplevel, false));
	assert(content_fills(source_pixels(0, 0, 1280, 720, 1280, 720), 1280, 720, toplevel, false));

	// Over the budget: the content and the largest stay, in stacking order.
	{
		std::vector<TreeSurface> tree{ { { 0, 0, 10, 10 } }, { { 0, 0, 100, 100 } }, { { 0, 0, 5, 5 } }, { { 0, 0, 50, 50 } } };
		assert((fit_layers(tree, { 0, 1, 2, 3 }, 2, 2) == std::vector<size_t>{ 1, 2 }));
		assert((fit_layers(tree, { 0, 1, 2, 3 }, 2, 3) == std::vector<size_t>{ 1, 2, 3 }));
		assert((fit_layers(tree, { 0, 1, 2, 3 }, 2, 8) == std::vector<size_t>{ 0, 1, 2, 3 }));
	}

	// Placement: a texel is (output + offset) * scale.
	auto texel = [](PointerMapping m, float flX, float flY) { return std::pair{ (flX + m.flOffsetX) * m.flScaleX, (flY + m.flOffsetY) * m.flScaleY }; };
	auto near = [](float a, float b) { return std::fabs(a - b) < 0.01f; };
	{
		// Window 1:1 at the output origin, a 200x100 texture at (50, 60) at its own size.
		PointerMapping m = place_surface({ 1.0f, 1.0f, 0.0f, 0.0f }, { 50, 60, 200, 100 }, 0, 0, 200, 100);
		auto [x0, y0] = texel(m, 50, 60);
		auto [x1, y1] = texel(m, 250, 160);
		assert(near(x0, 0) && near(y0, 0) && near(x1, 200) && near(y1, 100));
	}
	{
		// A window scaled 2x on the output and centred by 100,50: toplevel (50, 60) is at output
		// (200, 170); a 400x200 source box at (40, 20) fills the surface's 200x100 rect.
		PointerMapping window{ 0.5f, 0.5f, -100.0f, -50.0f };
		PointerMapping m = place_surface(window, { 50, 60, 200, 100 }, 40, 20, 400, 200);
		auto [x0, y0] = texel(m, 200, 170);
		auto [x1, y1] = texel(m, 600, 370);
		assert(near(x0, 40) && near(y0, 20) && near(x1, 440) && near(y1, 220));
	}
}
