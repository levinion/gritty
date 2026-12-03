platform_sources = files(
  'platform/posix_pty.cpp',
  'platform/single_instance.cpp',
)

if host_os == 'darwin'
  platform_sources += files(
    'platform/macos/ct_discovery.mm',
    'platform/macos/mac_input.mm',
    'platform/macos/kqueue_loop.mm',
    'platform/macos/cocoa_app.mm',
    'platform/macos/cocoa_surface.mm',
    'platform/macos/cocoa_view.mm',
    'platform/macos/iosurface_pool.mm',
    'platform/macos/application_icon.mm',
    'platform/macos/clipboard.mm',
  )
elif host_os == 'linux'
  platform_sources += files(
    'platform/linux/epoll_loop.cpp',
    'platform/linux/fc_discovery.cpp',
    'platform/linux/shm_pool.cpp',
    'platform/linux/wayland_display.cpp',
    'platform/linux/wayland_ime.cpp',
    'platform/linux/wayland_surface.cpp',
    'platform/linux/wl_clipboard.cpp',
    'platform/linux/xkb_input.cpp',
  )
  platform_sources += wayland_protocol_sources
endif

core_sources = files(
  'config/app_config.cpp',
  'config/cli.cpp',
  'config/toml_loader.cpp',
  'config/tomlc17.c',
  'core/screen_grid.cpp',
  'core/combining_store.cpp',
  'core/cell_extra_store.cpp',
  'core/terminal_engine.cpp',
  'core/terminal_modes.cpp',
  'core/vt_parser.cpp',
  'core/vt_dispatch.cpp',
  'core/vt_sgr.cpp',
  'core/vt_strings.cpp',
  'core/terminal_session.cpp',
  'core/kitty_graphics.cpp',
  'render/font_engine.cpp',
  'render/glyph_cache.cpp',
  'render/box_drawing.cpp',
  'render/cpu_renderer.cpp',
  'input/input_mapper.cpp',
  'input/mouse_tracker.cpp',
  'util/base64.cpp',
  'util/heap_trim.cpp',
) + platform_sources

# Exceptions are treated as programming errors, not control flow. Tests keep
# exceptions enabled for doctest.
no_exception_args = ['-fno-exceptions']
cpp_core_args = no_exception_args + ['-fno-rtti']

core_include_dirs = [inc_dir]
if host_os == 'linux'
  # Generated <name>-client-protocol.h files live in the build root.
  core_include_dirs += wayland_protocol_inc
endif

gritty_core_lib = static_library('gritty_core',
  core_sources,
  include_directories: core_include_dirs,
  dependencies: [common_deps, platform_deps],
  cpp_args: cpp_core_args,
  objcpp_args: no_exception_args,
)

gritty_core_dep = declare_dependency(
  link_with: gritty_core_lib,
  include_directories: core_include_dirs,
  dependencies: [common_deps, platform_deps],
)

gritty_sources = files(
  'main.cpp',
)

gritty_exe = executable('gritty',
  gritty_sources,
  dependencies: [gritty_core_dep],
  cpp_args: cpp_core_args,
  install: true,
)
