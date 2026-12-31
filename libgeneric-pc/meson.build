generic_sources = []
generic_args = ['-D__STDC_FORMAT_MACROS', '-D__STDC_CONSTANT_MACROS', '-Wfatal-errors']
generic_inc = [config_inc, hal_inc, include_directories('../common')]
generic_deps = [
	threads_dep,
	rt_dep,
	dependency('openthreads'),
	dependency('libavformat', version : '>= 53.21.1'),
	dependency('libavcodec', version : '>= 54.28.0'),
	dependency('libavutil'),
	dependency('libswresample'),
	dependency('libswscale'),
	dependency('sdl3', version : '>= 3.2.0'),
	dependency('glesv2'),
	dependency('mpv', version : '>= 1.108'),
	dependency('libdrm'),
]
if have_widevine
	generic_sources += 'cenc_stream.cpp'
endif

libgeneric = static_library('generic',
	generic_sources,
	'hardware_caps.c',
	'dmx.cpp',
	'dmx_file.cpp',
	'video.cpp',
	'audio.cpp',
	'init.cpp',
	'record.cpp',
	'glfb.cpp',
	'hdmi_cec.cpp',
	'mpv_player.cpp',
	'pip.cpp',
	'playback_mpv.cpp',
	c_args : generic_args,
	cpp_args : generic_args,
	include_directories : generic_inc,
	dependencies : generic_deps,
	pic : true,
)

install_headers(
	'audio_lib.h',
	'dmx_file.h',
	'glfb_priv.h',
	'hdmi_cec.h',
	'hdmi_cec_types.h',
	'linux-uapi-cec.h',
	'mpv_player.h',
	'playback_lib.h',
	'record_lib.h',
	'video_lib.h',
	'video_std.h',
	subdir : 'libgeneric-pc',
)
