catch2_dep = dependency('catch2-with-main', required: true)

srcdir = '../src'
unittest_src = []
foreach src : gamescope_core_src + ['Script/Script.cpp', 'convar_script.cpp']
	unittest_src += srcdir / src
endforeach

gamescope_tests = executable(
	'gamescope_tests',
	unittest_src + ['../src/color_helpers.cpp', 'test_color_helpers.cpp', 'test_convar.cpp', 'test_focus_placement.cpp', 'test_mangoapp_config.cpp', 'test_mangoapp_control.cpp', 'test_mode_list.cpp', 'test_present_timing_schedule.cpp', 'test_process.cpp', 'test_swapchain_wire.cpp', 'test_upscale.cpp', 'test_utils_commit_queue.cpp', 'test_utils_parsers.cpp', 'test_utils_string.cpp', 'test_utils_vblank_schedule.cpp', 'test_vrclient_detect.cpp'] + swapchain_client_src + limiter_client_src + [swapchain_server_header],
	include_directories: [srcdir, sol2_include],
	dependencies: [catch2_dep, luajit_dep, cap_dep, drm_dep, glm_dep, vulkan_dep, wlroots_dep, dep_wayland, wayland_server],
	cpp_args: gamescope_cpp_args,
)

reaper_test_helper = executable('reaper_test_helper', 'reaper_test_helper.cpp')

test('convar', gamescope_tests, args: ['[convar]'])
test('color_helpers', gamescope_tests, args: ['[color_helpers]'])
test('focus_placement', gamescope_tests, args: ['[focus_placement]'])
test('mangoapp_config', gamescope_tests, args: ['[mangoapp_config]'])
test('mangoapp_control', gamescope_tests, args: ['[mangoapp_control]'])
test('mode_list', gamescope_tests, args: ['[mode_list]'])
test('present_timing_schedule', gamescope_tests, args: ['[present_timing_schedule]'])
test('swapchain_wire', gamescope_tests, args: ['[swapchain_wire]'])
test('upscale', gamescope_tests, args: ['[upscale]'])
test('utils/commit_queue', gamescope_tests, args: ['[commit_queue]'])
test('utils/parsers', gamescope_tests, args: ['[parsers]'])
test('utils/process', gamescope_tests, args: ['[process]'], depends: [reaper_test_helper])
test('utils/string', gamescope_tests, args: ['[string]'])
test('utils/vblank_schedule', gamescope_tests, args: ['[vblank_schedule]'])
test('vrclient_detect', gamescope_tests, args: ['[vrclient_detect]'])

if get_option('enable_gamescope_wsi_layer')
	present_timing_layer_tests = executable(
		'present_timing_layer_tests',
		['test_present_timing.cpp', 'test_present_timing_layer.cpp', protocols_client_src, swapchain_server_header],
		dependencies: [catch2_dep, vkroots_dep, vulkan_dep, dep_xcb, dep_x11, dep_x11_xcb, glm_dep, wayland_client, wayland_server],
	)
	test('present_timing', present_timing_layer_tests, args: ['[present_timing]'])
	test('present_timing_layer', present_timing_layer_tests, args: ['[present_timing_layer]'])
endif

ags_output_mode_test = executable('ags_output_mode_test', 'test_ags_output_mode.cpp')
test('ags_output_mode', ags_output_mode_test)

ags_cursor_test = executable('ags_cursor_test', 'test_ags_cursor.cpp', include_directories: srcdir)
test('ags_cursor', ags_cursor_test)

ags_identity_test = executable('ags_identity_test', 'test_ags_identity.cpp')
test('ags_identity', ags_identity_test)
ags_rate_test = executable('ags_rate_test', 'test_ags_rate.cpp')
test('ags_rate', ags_rate_test)

ags_dmabuf_feedback_test = executable('ags_dmabuf_feedback_test', 'test_ags_dmabuf_feedback.cpp')
test('ags_dmabuf_feedback', ags_dmabuf_feedback_test)

ags_cross_gpu_test = executable('ags_cross_gpu_test', 'test_ags_cross_gpu.cpp')
test('ags_cross_gpu', ags_cross_gpu_test)

ags_follow_window_test = executable('ags_follow_window_test', 'test_ags_follow_window.cpp')
test('ags_follow_window', ags_follow_window_test)
ags_ready_size_test = executable('ags_ready_size_test', 'test_ags_ready_size.cpp')
test('ags_ready_size', ags_ready_size_test)
ags_frame_test = executable('ags_frame_test', 'test_ags_frame.cpp')
test('ags_frame', ags_frame_test)

ags_wine_wayland_test = executable('ags_wine_wayland_test', 'test_ags_wine_wayland.cpp')
test('ags_wine_wayland', ags_wine_wayland_test)
ags_tree_surfaces_test = executable('ags_tree_surfaces_test', 'test_ags_tree_surfaces.cpp')
test('ags_tree_surfaces', ags_tree_surfaces_test)

ags_remote_test = executable('ags_remote_test', 'test_ags_remote.cpp')
test('ags_remote', ags_remote_test)

ags_pipewire_thread_test = executable('ags_pipewire_thread_test', 'test_ags_pipewire_thread.cpp')
test('ags_pipewire_thread', ags_pipewire_thread_test, args: [files('../src/pipewire.cpp')])

ags_fullscreen_output_test = executable('ags_fullscreen_output_test', 'test_ags_fullscreen_output.cpp')
test('ags_fullscreen_output', ags_fullscreen_output_test)

ags_highlight_test = executable('ags_highlight_test', 'test_ags_highlight.cpp',
  '../src/ags_highlight.cpp', '../src/ags_highlight_render.cpp',
  dependencies: [dependency('yyjson'), dependency('cairo')])
test('ags_highlight', ags_highlight_test)
