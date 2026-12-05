project('myamp-linux', 'c', version: '1.0.14',
        default_options: ['c_std=c11', 'buildtype=release', 'warning_level=2'])

cc = meson.get_compiler('c')
gtk = dependency('gtk4', version: '>=4.12')
pulse = dependency('libpulse')
math = cc.find_library('m')
threads = dependency('threads')

player = executable('myamp', 'linux/main.c', 'linux/audio.c', 'linux/tracks.c', 'linux/mpris.c',
           c_args: ['-D_GNU_SOURCE', '-DMYAMP_VERSION="' + meson.project_version() + '"'],
           dependencies: [gtk, pulse, math, threads], install: true)

python = import('python').find_installation('python3')
foreach server : ['pulseaudio', 'pipewire']
  test('playback-' + server, python,
       args: [files('linux/tests/playback.py'), player, server],
       is_parallel: false, timeout: 180)
endforeach

install_data('linux/io.github.RD1309.MyAmp.desktop', install_dir: get_option('datadir') / 'applications')
install_data('linux/io.github.RD1309.MyAmp.svg',
             install_dir: get_option('datadir') / 'icons/hicolor/scalable/apps')
