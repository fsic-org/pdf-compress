project('pdf-compress', 'c',
  version: '2.0.0',
  default_options: [
    'c_std=c11',
    'warning_level=2',
  ],
)

gtk_dep = dependency('gtk+-3.0')

sources = files(
  'src/main.c',
  'src/window.c',
  'src/compressor.c',
)

if host_machine.system() == 'darwin'
  add_languages('objc', native: false)
  sources += files('src/macos_icon.m')
endif

executable('pdf-compress',
  sources,
  dependencies: [gtk_dep],
  win_subsystem: 'windows',
  install: true,
)

if host_machine.system() not in ['windows', 'darwin']
  install_data('data/pdf-compress.desktop',
    install_mode: 'rw-r--r--',
    install_dir: get_option('datadir') / 'applications',
  )

  foreach size : ['16', '24', '32', '48', '64', '96', '128', '256']
    install_data('data/icons/' + size + '.png',
      rename: 'pdf-compress.png',
      install_mode: 'rw-r--r--',
      install_dir: get_option('datadir') / 'icons/hicolor/' + size + 'x' + size + '/apps',
    )
  endforeach
endif
