project('sp12-autoframe', 'cpp',
  version: '0.1',
  default_options: ['cpp_std=c++17', 'warning_level=2', 'buildtype=release'])

gst_dep = dependency('gstreamer-1.0')
gstvideo_dep = dependency('gstreamer-video-1.0')
gstbase_dep = dependency('gstreamer-base-1.0')
openvino_dep = dependency('openvino')
opencv_dep = dependency('opencv5')

plugin_dir = get_option('libdir') / 'gstreamer-1.0'

shared_library('gstsp12autoframe',
  ['src/gstsp12autoframe.cpp', 'src/gstsp12bt601.cpp', 'src/gstsp12isplock.cpp', 'src/gstsp12blur.cpp',
   'src/yunet.cpp', 'src/segmenter.cpp'],
  dependencies: [gst_dep, gstbase_dep, gstvideo_dep, openvino_dep, opencv_dep],
  # The per-pixel blend loops vectorise at -O2 only with the dynamic cost
  # model (makepkg builds with -O2): 2.6 ms -> 0.55 ms per 1080p frame.
  cpp_args: ['-fvect-cost-model=dynamic'],
  install: true,
  install_dir: plugin_dir,
  name_prefix: '')
