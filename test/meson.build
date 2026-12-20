# So we don't have to reorganize the entire directory tree.
incdir = include_directories('../')
outdir = join_paths(build_root, 'test', 'out')
refdir = ''

# Convenient testing libraries. An adhoc collection of
# mpv objects that test_utils.c needs. Stuff will probably
# break if core things are carelessly moved around.
test_utils_args = []
test_utils_files = [
    'audio/chmap.c',
    'audio/format.c',
    'common/common.c',
    'misc/bstr.c',
    'misc/dispatch.c',
    'misc/json.c',
    'misc/language.c',
    'misc/node.c',
    'misc/path_utils.c',
    'misc/random.c',
    'misc/thread_tools.c',
    'options/m_config_core.c',
    'options/m_config_frontend.c',
    'options/m_option.c',
    'osdep/io.c',
    'osdep/timer.c',
    timer_source,
    'ta/ta.c',
    'ta/ta_talloc.c',
    'ta/ta_utils.c'
]

test_utils_deps = [libavutil, libm]

if win32
    test_utils_files += 'osdep/windows_utils.c'
endif

if features['android']
    test_utils_files += 'osdep/android/strnlen.c'
endif

if features['pthread-debug']
    test_utils_files += 'osdep/threads-posix.c'
endif

# The zimg code requires using threads.
if not features['win32-threads']
    test_utils_deps += pthreads
endif

if features['win32-desktop']
    test_utils_deps += [cc.find_library('imm32'),
                        cc.find_library('pathcch'),
                        cc.find_library('winmm')]
endif
test_utils_objects = libmpv.extract_objects(test_utils_files)
test_utils = static_library('test-utils', 'test_utils.c', include_directories: incdir,
                            c_args: test_utils_args, objects: test_utils_objects,
                            dependencies: test_utils_deps)

# For getting imgfmts and stuff.
img_utils_files = [
    'misc/thread_pool.c',
    'video/csputils.c',
    'video/fmt-conversion.c',
    'video/img_format.c',
    'video/mp_image.c',
    'video/sws_utils.c'
]
if features['zimg']
    img_utils_files += ['video/repack.c', 'video/zimg.c']
endif

img_utils_objects = libmpv.extract_objects(img_utils_files)
img_utils = static_library('img-utils', 'img_utils.c', include_directories: incdir,
                           dependencies: [libavcodec, libplacebo], objects: img_utils_objects)

# The actual tests.
config_ignore_options = executable('config-ignore-options', 'config_ignore_options.c',
                                   include_directories: incdir, link_with: [img_utils, test_utils],
                                   dependencies: test_utils_deps)
test('config-ignore-options', config_ignore_options)

player_video_functions = custom_target('player-video-functions',
    input: files('../player/video.c', '../player/core.h'),
    output: 'player_video_functions.h',
    depend_files: files('vo_android_frame.py'),
    command: [python, files('player_video.py'), '--source', '@INPUT0@',
              '--header', '@INPUT1@', '--generate', '@OUTPUT@'])
player_video = executable('player-video', ['player_video.c', player_video_functions],
                         include_directories: incdir, link_with: test_utils,
                         dependencies: test_utils_deps)
test('player-video', player_video)

demux_track_refresh_functions = custom_target('demux-track-refresh-functions',
    input: files('../demux/demux.c'), output: 'demux_track_refresh_functions.h',
    depend_files: files('vo_android_frame.py'),
    command: [python, files('demux_track_refresh.py'), '@INPUT@', '@OUTPUT@'])
demux_track_refresh = executable('demux-track-refresh',
    ['demux_track_refresh.c', demux_track_refresh_functions],
    include_directories: incdir, link_with: test_utils,
    dependencies: test_utils_deps)
test('demux-track-refresh', demux_track_refresh)

vo_vsync_functions = custom_target('vo-vsync-functions',
    input: files('../video/out/vo.c', '../video/out/vo.h'),
    output: ['vo_vsync_functions.h', 'vo_vsync_types.h'],
    depend_files: files('vo_android_frame.py'),
    command: [python, files('vo_vsync.py'), '--source', '@INPUT0@',
              '--header', '@INPUT1@', '--generate', '@OUTPUT0@'])
vo_vsync = executable('vo-vsync', ['vo_vsync.c', vo_vsync_functions],
                      include_directories: incdir, dependencies: libm)
test('vo-vsync', vo_vsync)

motion_clock = executable('motion-clock', 'motion_clock.c',
                          include_directories: incdir, dependencies: libm)
test('motion-clock', motion_clock)

if features['vulkan']
    vulkan_present = executable('vulkan-present', 'vulkan_present.c',
                                include_directories: incdir)
    test('vulkan-present', vulkan_present)

    motion_shaders = custom_target('motion-shaders',
        input: files('../video/out/gpu_next/motion.c', '../video/out/gpu_next/video.c'),
        output: 'gpu_motion_shaders.h',
        command: [python, files('gpu_motion.py'), '--source', '@INPUT0@',
                  '--vo-source', '@INPUT1@',
                  '--generate', '@OUTPUT@'])
    gpu_motion = executable('gpu-motion',
        ['gpu_motion.c', motion_shaders], link_with: libmpv_motion,
        include_directories: incdir, dependencies: [libplacebo, libm])
    test('gpu-motion', gpu_motion, suite: 'gpu')

    hwdec_copy = custom_target('gpu-hwdec-copy',
        input: files('../video/out/gpu_next/video.c'),
        output: 'gpu_hwdec_copy.h',
        command: [python, files('gpu_hwdec.py'), '--source', '@INPUT@',
                  '--generate', '@OUTPUT@'])
    gpu_hwdec = executable('gpu-hwdec', ['gpu_hwdec.c', hwdec_copy],
                           include_directories: incdir, dependencies: libplacebo)
    test('gpu-hwdec', gpu_hwdec, suite: 'gpu')
endif

disc_still_header = custom_target('disc-still-functions',
    input: files('../demux/demux_disc.c', '../stream/stream_bluray.c', '../player/discnav.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'disc_still_functions.h',
    command: [python, files('disc_still.py'), '--generate', '@OUTPUT@'])
disc_still = executable('disc-still', ['disc_still.c', disc_still_header])
test('disc-still', disc_still)

dvdnav_commands_header = custom_target('dvdnav-commands-functions',
    input: files('../stream/stream_dvdnav.c', '../stream/stream.h'),
    depend_files: files('vo_android_frame.py'),
    output: 'dvdnav_commands_functions.h',
    command: [python, files('dvdnav_commands.py'), '--generate', '@OUTPUT@'])
dvdnav_commands = executable('dvdnav-commands',
    ['dvdnav_commands.c', dvdnav_commands_header])
test('dvdnav-commands', dvdnav_commands)

if features['lua']
    lua_test = find_program('luajit', 'lua5.2', 'lua52', 'lua5.1', 'lua51', 'lua',
                            native: true, required: false)
    if lua_test.found()
        test('stats-audio', lua_test,
             args: [files('stats_audio.lua'), files('../player/lua/stats.lua')])
        test('stats-motion', lua_test,
             args: [files('stats_motion.lua'), files('../player/lua/stats.lua')])
        test('stats-dolby-vision', lua_test,
             args: [files('stats_dolby_vision.lua'), files('../player/lua/stats.lua')])
    endif
endif

hwdec_policy_header = custom_target('hwdec-policy-functions',
    input: files('../video/decode/vd_lavc.c', '../player/command.c',
                 '../filters/f_decoder_wrapper.c', '../filters/f_decoder_wrapper.h'),
    depend_files: files('vo_android_frame.py'),
    output: 'hwdec_policy_functions.h',
    command: [python, files('hwdec_policy.py'), '--generate', '@OUTPUT@'])
hwdec_policy = executable('hwdec-policy', ['hwdec_policy.c', hwdec_policy_header])
test('hwdec-policy', hwdec_policy)

android_surface_frame_header = custom_target('android-surface-frame-functions',
    input: files('../video/out/android_common.c', '../video/out/vo.h',
                 '../player/command.c', '../player/command.h', '../video/out/vo.c',
                 '../sub/osd.c', '../common/common.c', '../video/mp_image.c',
                 '../video/out/aspect.c',
                 '../video/out/vo_gpu_next.c', '../video/out/gpu_next/video.c',
                 '../video/out/vo_gpu.c', '../video/out/vo_mediacodec_embed.c',
                 '../video/out/opengl/context_android.c'),
    depend_files: files('vo_android_frame.py'),
    output: ['android_surface_frame_functions.h', 'android_surface_frame_types.h'],
    command: [python, files('android_surface_frame.py'), '--generate', '@OUTPUT0@'])
android_surface_frame = executable('android-surface-frame',
    ['android_surface_frame.c', android_surface_frame_header], dependencies: libm)
test('android-surface-frame', android_surface_frame)

android_video_output_header = custom_target('android-video-output-functions',
    input: files('../player/video.c', '../player/loadfile.c',
                 '../player/playloop.c', '../player/command.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'android_video_output_functions.h',
    command: [python, files('android_video_output.py'), '--generate', '@OUTPUT@'])
android_video_output_cargs = ['-Wno-unused-parameter']
if cc.get_argument_syntax() == 'msvc'
    android_video_output_cargs = ['/wd4100']
endif
android_video_output = executable('android-video-output',
    ['android_video_output.c', android_video_output_header],
    c_args: android_video_output_cargs)
test('android-video-output', android_video_output)
non_android_video_output = executable('non-android-video-output',
    ['android_video_output.c', android_video_output_header],
    c_args: android_video_output_cargs + ['-DHAVE_ANDROID=0'])
test('non-android-video-output', non_android_video_output)

target_hint_functions = custom_target('target-hint-functions',
    input: files('../video/out/gpu/video.c', '../video/out/gpu/video.h',
                 '../video/out/gpu_next/video.c'),
    output: 'target_hint_functions.h',
    command: [python, files('target_hint.py'), '--generate', '@OUTPUT@'])
target_hint = executable('target-hint', ['target_hint.c', target_hint_functions],
                         dependencies: libm)

test('target-hint', target_hint)

chmap_files = [
    'audio/chmap_avchannel.c',
    'audio/chmap_sel.c',
]
chmap_objects = libmpv.extract_objects(chmap_files)
chmap = executable('chmap', 'chmap.c', include_directories: incdir,
                   dependencies: [libavutil], objects: chmap_objects,
                   link_with: test_utils)
test('chmap', chmap)

swresample_files = [
    'audio/aframe.c',
    'audio/chmap_avchannel.c',
    'audio/fmt-conversion.c',
    'demux/packet.c',
    'demux/packet_pool.c',
    'filters/f_swresample.c',
    'filters/filter.c',
    'filters/frame.c',
]
swresample_objects = libmpv.extract_objects(swresample_files)
swresample = executable('swresample', 'swresample.c', include_directories: incdir,
                        dependencies: [libavcodec, libavutil, libswresample, libplacebo],
                        objects: swresample_objects, link_with: [img_utils, test_utils])
test('swresample', swresample)

aframe_objects = libmpv.extract_objects('audio/aframe.c',
                                       'audio/chmap_avchannel.c',
                                       'audio/fmt-conversion.c')
aframe = executable('aframe', 'aframe.c', include_directories: incdir,
                    dependencies: [libavutil], objects: aframe_objects,
                    link_with: test_utils)
test('aframe', aframe)

gpu_dumb_headers = custom_target('gpu-dumb-headers',
    input: files('../video/out/gpu/video.c', '../video/out/gpu/utils.c',
                 '../video/out/gpu/utils.h', '../video/mp_image.c'),
    depend_files: files('vo_android_frame.py'),
    output: ['vo_gpu_dumb_functions.h', 'vo_gpu_dumb_types.h'],
    command: [python, files('vo_gpu_dumb.py'), '--generate', '@OUTPUT0@'])
gpu_dumb = executable('gpu-dumb', ['vo_gpu_dumb.c', gpu_dumb_headers],
                      dependencies: libm)
test('gpu-dumb', gpu_dumb)

gpu_osd_source = custom_target('gpu-osd-source',
    input: files('../video/out/gpu/ra.h', '../video/out/gpu/osd.c',
                 '../video/out/gpu/shader_cache.c'),
    depend_files: files('vo_android_frame.py', 'vo_gpu_dumb.py'),
    output: 'vo_gpu_osd.c',
    command: [python, files('vo_gpu_osd.py'), '--generate', '@OUTPUT@'])
gpu_osd = executable('gpu-osd', gpu_osd_source)
test('gpu-osd', gpu_osd)

gpu_next_headers = custom_target('gpu-next-mapping-headers',
    input: files('../video/mp_image.h', '../video/out/gpu/hwdec.h',
                 '../video/mp_image.c', '../video/out/gpu_next/video.c',
                 '../video/out/gpu_next/context.c',
                 '../video/out/vo_gpu_next.c',
                 '../video/out/gpu_next/motion.h', '../video/out/vo.h',
                 '../player/command.c', '../options/m_property.h',
                 '../video/out/vo.c', '../common/common.c', '../common/common.h'),
    output: ['vo_gpu_next_contracts.h', 'vo_gpu_next_functions.h'],
    command: [python, files('vo_gpu_next.py'), '--mpv', source_root,
              '--generate', '@OUTPUT0@', '@OUTPUT1@'])
gpu_next_mapping_deps = [libm]
if not win32
    gpu_next_mapping_deps += pthreads
endif
gpu_next_mapping = executable('gpu-next-mapping',
                              ['vo_gpu_next.c', gpu_next_headers],
                              dependencies: gpu_next_mapping_deps)
test('gpu-next-mapping', gpu_next_mapping)

gpu_next_preinit_header = custom_target('gpu-next-preinit-header',
    input: files('../video/out/vo_gpu_next.c'),
    output: 'vo_gpu_next_preinit.h',
    command: [python, files('vo_gpu_next.py'), '--mpv', source_root,
              '--generate-preinit', '@OUTPUT@'])
gpu_next_preinit = executable('gpu-next-preinit',
                              ['vo_gpu_next_preinit.c', gpu_next_preinit_header])
test('gpu-next-preinit', gpu_next_preinit)

aimage_mapper_header = custom_target('aimage-mapper-functions',
    input: files('../video/out/hwdec/hwdec_aimagereader.c'),
    output: 'aimage_mapper_functions.h',
    command: [python, files('aimage_mapper.py'), '--generate', '@OUTPUT@'])
aimage_mapper = executable('aimage-mapper', ['aimage_mapper.c', aimage_mapper_header])
test('aimage-mapper', aimage_mapper)

aimage_vulkan_headers = custom_target('aimage-vulkan-functions',
    input: files('../video/out/hwdec/hwdec_aimagereader_vk_direct.c',
                 '../video/out/gpu/hwdec.h'),
    depend_files: files('vo_gpu_next.py'),
    output: ['aimage_vulkan_functions.h', 'aimage_vulkan_types.h'],
    command: [python, files('aimage_mapper.py'), '--vulkan',
              '--source', '@INPUT0@', '--generate', '@OUTPUT0@'])
foreach coupled : [false, true]
    name = coupled ? 'aimage-vulkan-coupled' : 'aimage-vulkan'
    test(name, executable(name, ['aimage_vulkan.c', aimage_vulkan_headers],
        c_args: coupled ? ['-DPL_HAVE_VULKAN_YCBCR_COUPLED_FILTERS=1'] : []))
endforeach

aimage_timestamp_header = custom_target('aimage-timestamp-functions',
    input: files('../video/out/hwdec/hwdec_aimagereader.c'),
    output: 'aimage_timestamp_functions.h',
    command: [python, files('aimage_mapper.py'), '--acquire', '--generate', '@OUTPUT@'])
aimage_timestamp = executable('aimage-timestamp',
    ['aimage_timestamp.c', aimage_timestamp_header])
test('aimage-timestamp', aimage_timestamp)

aimage_gl_header = custom_target('aimage-gl-functions',
    input: files('../video/out/hwdec/hwdec_aimagereader.c'),
    output: 'aimage_gl_functions.h',
    command: [python, files('aimage_gl.py'), '--generate', '@OUTPUT@'])
aimage_gl = executable('aimage-gl', ['aimage_gl.c', aimage_gl_header])
test('aimage-gl', aimage_gl)

android_osd_source = custom_target('android-osd-contracts-source',
    input: files('../video/out/android_osd_overlay.c', '../video/out/aspect.c',
                 '../player/command.c', '../sub/osd.c', '../sub/sd_ass.c',
                 '../sub/sd_lavc.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'android_osd_contracts.c',
    command: [python, files('android_osd_overlay.py'), '--generate', '@OUTPUT@'])
android_osd = executable('android-osd-contracts', android_osd_source,
                         dependencies: libm)
test('android-osd-contracts', android_osd)

image_subs_functions = custom_target('image-subs-functions',
    input: files('../sub/sd_lavc.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'image_subs_functions.h',
    command: [python, files('image_subs.py'), '--generate', '@OUTPUT@'])
image_subs = executable('image-subs', ['image_subs.c', image_subs_functions],
                        dependencies: libm)
test('image-subs', image_subs)

subtitle_offset_functions = custom_target('subtitle-offset-functions',
    input: files('../sub/img_convert.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'subtitle_offset_functions.h',
    command: [python, files('subtitle_offset.py'), '--generate', '@OUTPUT@'])
subtitle_offset = executable('subtitle-offset',
    ['subtitle_offset.c', subtitle_offset_functions], dependencies: libm)
test('subtitle-offset', subtitle_offset)

ass_color_functions = custom_target('ass-color-functions',
    input: files('../sub/osd.h', '../sub/packer.c', '../sub/sd_ass.c',
                 '../sub/img_convert.c', '../video/csputils.c'),
    depend_files: files('vo_android_frame.py'),
    output: ['ass_color_functions.h', 'ass_color_types.h'],
    command: [python, files('ass_color.py'), '--generate', '@OUTPUT0@'])
ass_color = executable('ass-color', ['ass_color.c', ass_color_functions],
                       dependencies: libm)
test('ass-color', ass_color)

android_frame_functions = custom_target('android-frame-contracts-functions',
    input: files('../video/out/vo.c', '../video/out/vo.h', '../player/playloop.c'),
    output: ['vo_android_frame_functions.h', 'vo_android_frame_types.h'],
    command: [python, files('vo_android_frame.py'), '--generate', '@OUTPUT0@'])
android_frame = executable('android-frame-contracts',
    ['vo_android_frame.c', android_frame_functions], dependencies: libm)
test('android-frame-contracts', android_frame)

json = executable('json', 'json.c', include_directories: [incdir, incdir_public], link_with: test_utils)
test('json', json)

linked_list = executable('linked-list', files('linked_list.c'), include_directories: incdir)
test('linked-list', linked_list)

timer = executable('timer', files('timer.c'), include_directories: incdir, link_with: test_utils)
test('timer', timer)

format = executable('format', files('format.c'), include_directories: incdir, link_with: test_utils)
test('format', format)

language = executable('language', files('language.c'), include_directories: incdir, link_with: test_utils)
test('language', language)

codepoint_width = executable('codepoint-width', files('codepoint_width.c'),
                             objects: libmpv.extract_objects('misc/codepoint_width.c'),
                             include_directories: incdir, link_with: test_utils)
test('codepoint-width', codepoint_width)

paths_objects = libmpv.extract_objects('options/path.c', path_source)
paths = executable('paths', 'paths.c', include_directories: incdir,
                   objects: paths_objects, link_with: test_utils)
test('paths', paths)

stream_lavf = executable('stream-lavf', 'stream_lavf.c',
    include_directories: incdir,
    dependencies: [libavformat, libavutil],
    link_with: test_utils,
    c_args: cc.get_supported_arguments('-ffunction-sections', '-fdata-sections'),
    link_args: cc.get_supported_link_arguments('-Wl,--gc-sections',
                                              '-Wl,--no-export-dynamic',
                                              '-Wl,-dead_strip'))
test('stream-lavf', stream_lavf)

if features['libcurl']
    avio_crypto_objects = libmpv.extract_objects('demux/avio_crypto.c')
    avio_crypto = executable('avio-crypto', files('avio_crypto.c'),
                             include_directories: incdir,
                             dependencies: [libavformat, libavutil],
                             objects: avio_crypto_objects,
                             link_with: test_utils)
    test('avio-crypto', avio_crypto)

    if not meson.is_cross_build()
        curl_range = executable('curl-initial-range', 'curl_initial_range.c',
            include_directories: [incdir, incdir_public],
            objects: libmpv.extract_all_objects(recursive: true),
            dependencies: dependencies)
        test('curl-initial-range', python,
            args: [files('curl_initial_range.py'), curl_range],
            env: ['no_proxy=127.0.0.1'])
    endif
endif

if get_option('libmpv')
    file = join_paths(source_root, 'etc', 'mpv-icon-8bit-16x16.png')

    exe = executable('libmpv-test-file-loading', 'libmpv_test_file_loading.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-file-loading', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-lavfi-complex', 'libmpv_test_lavfi_complex.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-lavfi-complex', exe, args: file, suite: 'libmpv')

    exe = executable('libmpv-test-options', 'libmpv_test_options.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-options', exe, suite: 'libmpv')

    script_args = []
    if features['cplugins']
        script_args += shared_module('unload-script', 'unload_script.c',
                                     include_directories: incdir_public)
    endif
    exe = executable('libmpv-test-unload-script', 'libmpv_test_unload_script.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-test-unload-script', exe, args: script_args, suite: 'libmpv')

    exe = executable('libmpv-test-aes-ctr', 'libmpv_test_aes_ctr.c',
                     include_directories: incdir,
                     dependencies: [libmpv_dep, libavutil])
    test('libmpv-test-aes-ctr', exe, suite: 'libmpv')

    # Old versions of ffmpeg are bugged when setting forced tracks and older
    # versions of meson don't support the custom version checking argument.
    if meson.version().version_compare('>= 1.5.0')
        ffmpeg = find_program('ffmpeg', required: false, version: '>= 6.1', version_argument: '-version')
        if ffmpeg.found()
            subdir('samples')
        endif
    endif

    exe = executable('libmpv-encode', 'libmpv_encode.c',
                     include_directories: incdir, dependencies: libmpv_dep)
    test('libmpv-encode', exe, suite: 'libmpv')

    mpvlib = libmpv
    shared = get_option('default_library') == 'shared'
    if get_option('default_library') == 'both'
        mpvlib = libmpv.get_shared_lib()
        shared = true
    endif
    if shared
        exe = executable('libmpv-lifetime', sources: 'libmpv_lifetime.c',
                         include_directories: incdir_public)
        test('libmpv-lifetime', exe, depends: mpvlib, suite: 'libmpv')
    endif
endif

# Supported libavutil versions that work with these tests.
# Will need to be manually updated when ffmpeg adds/removes more formats in the future.
if libavutil.version().version_compare('>= 60.8.100') and libavutil.version().version_compare('< 61.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg8')
elif libavutil.version().version_compare('>= 59.0.100') and libavutil.version().version_compare('< 60.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg7')
elif libavutil.version().version_compare('>= 58.27.100') and libavutil.version().version_compare('< 59.0.100')
    refdir = join_paths(source_root, 'test', 'ref', 'ffmpeg6')
endif

if refdir != ''
# The CI can randomly fail if libavutil isn't explicitly linked again here.
    img_format = executable('img-format', 'img_format.c', include_directories: incdir,
                            dependencies: [libavutil, libplacebo], link_with: [img_utils, test_utils])
    test('img-format', img_format, args: [refdir, outdir], suite: 'ffmpeg')


    scale_sws_objects = libmpv.extract_objects('video/image_writer.c',
                                               'video/repack.c')
    scale_sws = executable('scale-sws', ['scale_sws.c', 'scale_test.c'], include_directories: incdir,
                           objects: scale_sws_objects, dependencies: [libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                           link_with: [img_utils, test_utils])
    test('scale-sws', scale_sws, args: [refdir, outdir], suite: 'ffmpeg')

    if features['zimg']
        repack_objects = libmpv.extract_objects('sub/draw_bmp.c')
        repack = executable('repack', 'repack.c', include_directories: incdir, objects: repack_objects,
                            dependencies: [libavutil, libswscale, zimg, libplacebo], link_with: [img_utils, test_utils])
        test('repack', repack, args: [refdir, outdir], suite: 'ffmpeg')

        scale_zimg_objects = libmpv.extract_objects('video/image_writer.c')
        scale_zimg = executable('scale-zimg', ['scale_test.c', 'scale_zimg.c'], include_directories: incdir,
                                objects: scale_zimg_objects, dependencies:[libavutil, libavformat, libswscale, jpeg, zimg, libplacebo],
                                link_with: [img_utils, test_utils])
        test('scale-zimg', scale_zimg, args: [refdir, outdir], suite: 'ffmpeg')
    endif
endif

if features['audiotrack']
    ad_passthrough = executable('ad-passthrough', 'ad_passthrough.c',
        include_directories: incdir,
        dependencies: [libavutil, libavcodec, libavformat,
                      libplacebo.partial_dependency(compile_args: true, includes: true)],
        objects: aframe_objects,
        link_with: test_utils,
        c_args: ['-ffunction-sections', '-fdata-sections'],
        link_args: ['-Wl,--gc-sections'])
    test('ad-passthrough', ad_passthrough,
         args: join_paths(source_root, 'test/ref/passthrough'))

    decoder_passthrough = executable('decoder-passthrough', 'decoder_passthrough.c',
        include_directories: incdir,
        dependencies: [libavutil,
                      libplacebo.partial_dependency(compile_args: true, includes: true)],
        objects: aframe_objects, link_with: test_utils,
        c_args: ['-ffunction-sections', '-fdata-sections'],
        link_args: ['-Wl,--gc-sections'])
    test('decoder-passthrough', decoder_passthrough)

    # Keep unused driver/core functions discardable when cplugins adds -rdynamic.
    ao_audiotrack = executable('ao-audiotrack', 'ao_audiotrack.c',
        '../audio/chmap_sel.c', '../audio/out/ao.c',
        include_directories: [incdir, include_directories('../include')],
        dependencies: [libavutil],
        objects: aframe_objects, link_with: test_utils,
        c_args: ['-ffunction-sections', '-fdata-sections'],
        link_args: ['-Wl,--gc-sections', '-Wl,--no-export-dynamic'])
    test('ao-audiotrack', ao_audiotrack)

    ao_buffer = executable('ao-buffer', 'ao_buffer.c',
        include_directories: incdir, dependencies: [libavutil],
        objects: aframe_objects, link_with: test_utils,
        c_args: ['-ffunction-sections', '-fdata-sections'],
        link_args: ['-Wl,--gc-sections', '-Wl,--no-export-dynamic'])
    test('ao-buffer', ao_buffer)

    output_chain = executable('output-chain', 'output_chain.c',
        include_directories: incdir,
        dependencies: [libavutil,
                      libplacebo.partial_dependency(compile_args: true, includes: true)],
        objects: aframe_objects, link_with: test_utils,
        c_args: ['-ffunction-sections', '-fdata-sections'],
        link_args: ['-Wl,--gc-sections'])
    test('output-chain', output_chain)
endif

if features['dvdnav']
    dvdnav_test = executable('dvdnav', 'dvdnav.c',
        gnu_symbol_visibility: 'hidden',
        include_directories: incdir,
        dependencies: [libavutil, libplacebo,
                      dvdnav.partial_dependency(compile_args: true, includes: true)],
        link_with: [img_utils, test_utils],
        c_args: cc.get_supported_arguments('-ffunction-sections', '-fdata-sections'),
        link_args: cc.get_supported_link_arguments('-Wl,--gc-sections',
                                                   '-Wl,--no-export-dynamic',
                                                   '-Wl,-dead_strip'))
    test('dvdnav', dvdnav_test)
endif

bluray_rate_header = custom_target('bluray-rate-functions',
    input: files('../stream/stream_bluray.c'),
    output: 'bluray_rate_functions.h',
    command: [python, files('bluray_rate.py'), '--generate', '@OUTPUT@'])
bluray_rate = executable('bluray-rate', ['bluray_rate.c', bluray_rate_header])
test('bluray-rate', bluray_rate)

dovi_bsf_header = custom_target('dovi-bsf-functions',
    input: files('../demux/dovi_split.c', '../demux/dovi_packet_pair.c',
                 '../demux/dovi_packet_pair.h', '../demux/demux.h',
                 '../demux/demux_mkv.c', '../demux/demux_lavf.c',
                 '../demux/stheader.h', '../options/options.h'),
    depend_files: files('vo_android_frame.py'),
    output: 'dovi_bsf_functions.h',
    command: [python, files('dovi_bsf.py'), '--generate', '@OUTPUT@'])
dovi_bsf = executable('dovi-bsf', ['dovi_bsf.c', dovi_bsf_header])
test('dovi-bsf', dovi_bsf)

dovi_fel_header = custom_target('dovi-fel-functions',
    input: files('../video/hwdec.c', '../video/out/gpu/hwdec.c',
                 '../filters/f_enhancement_pair.c',
                 '../filters/f_decoder_wrapper.c',
                 '../video/out/vo.h', '../video/out/vo_gpu_next.c',
                 '../video/out/hwdec/hwdec_aimagereader.c',
                 '../video/out/hwdec/hwdec_aimagereader_vk.c'),
    depend_files: files('vo_android_frame.py'),
    output: ['dovi_fel_functions.h', 'dovi_fel_types.h'],
    command: [python, files('dovi_fel.py'), '--generate', '@OUTPUT0@'])
dovi_fel = executable('dovi-fel', ['dovi_fel.c', dovi_fel_header])
test('dovi-fel', dovi_fel)

dovi_fel_pairing_header = custom_target('dovi-fel-pairing-functions',
    input: files('../filters/f_enhancement_pair.c',
                 '../filters/f_enhancement_pair.h', '../player/video.c'),
    depend_files: files('vo_android_frame.py'),
    output: 'dovi_fel_pairing_functions.h',
    command: [python, files('dovi_fel.py'), '--generate-pairing', '@OUTPUT@'])
dovi_fel_pairing = executable('dovi-fel-pairing',
    ['dovi_fel_pairing.c', dovi_fel_pairing_header])
test('dovi-fel-pairing', dovi_fel_pairing)

disc_segment_headers = custom_target('disc-segment-functions',
    input: files('../demux/demux_disc.c', '../stream/stream.h'),
    output: ['disc_segments_functions.h', 'disc_segment_types.h'],
    depend_files: files('vo_android_frame.py'),
    command: [python, files('disc_segments.py'), '--generate', '@OUTPUT0@'])
disc_segments = executable('disc-segments', ['disc_segments.c', disc_segment_headers])
test('disc-segments', disc_segments)

dvd_segment_header = custom_target('dvd-segment-functions',
    input: files('../stream/stream_dvdnav.c'),
    output: 'dvd_segments_functions.h',
    depend_files: files('vo_android_frame.py'),
    command: [python, files('dvd_segments.py'), '--generate', '@OUTPUT@'])
dvd_segments = executable('dvd-segments', ['dvd_segments.c', dvd_segment_header])
test('dvd-segments', dvd_segments)

decoder_lifecycle_header = custom_target('decoder-lifecycle-functions',
    input: files('../player/video.c', '../player/audio.c', '../player/playloop.c'),
    output: 'decoder_lifecycle_functions.h',
    depend_files: files('vo_android_frame.py'),
    command: [python, files('decoder_lifecycle.py'), '--generate', '@OUTPUT@'])
decoder_lifecycle = executable('decoder-lifecycle', ['decoder_lifecycle.c', decoder_lifecycle_header])
test('decoder-lifecycle', decoder_lifecycle)

filter_options_header = custom_target('filter-options-functions',
    input: files('../player/command.c'),
    output: 'filter_options_functions.h',
    depend_files: files('vo_android_frame.py'),
    command: [python, files('filter_options.py'), '--generate', '@OUTPUT@'])
filter_options = executable('filter-options', ['filter_options.c', filter_options_header])
test('filter-options', filter_options)

vo_decoder_flush_header = custom_target('vo-decoder-flush-functions',
    input: files('../player/playloop.c', '../player/video.c',
                 '../video/decode/vd_lavc.c', '../video/out/gpu/video.c',
                 '../video/out/vo.c', '../video/out/vo.h'),
    depend_files: files('vo_android_frame.py'),
    output: ['vo_decoder_flush_functions.h', 'vo_decoder_flush_types.h'],
    command: [python, files('vo_decoder_flush.py'), '--generate', '@OUTPUT0@'])
vo_decoder_flush_deps = []
if host_machine.system() != 'windows'
    vo_decoder_flush_deps += pthreads
endif
vo_decoder_flush = executable('vo-decoder-flush',
    ['vo_decoder_flush.c', vo_decoder_flush_header],
    dependencies: vo_decoder_flush_deps)
test('vo-decoder-flush', vo_decoder_flush)
