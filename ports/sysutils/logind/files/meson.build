# Inix's logind: the daemon, logind-run, and sd-login (as libsystemd).
project('logind', 'c', version: '1', license: 'MIT')

glib = dependency('glib-2.0')
gio = dependency('gio-unix-2.0')
seat = dependency('libseat')

executable('logind', 'logind.c', dependencies: [glib, gio, seat], install: true,
	   install_dir: get_option('sbindir'))
executable('logind-run', 'logind-run.c', dependencies: [glib, gio], install: true)

libsystemd = shared_library('systemd', 'sd-login.c', version: '0.41.0', soversion: '0',
			    install: true)
install_headers('sd-login.h', subdir: 'systemd')
import('pkgconfig').generate(libsystemd, name: 'libsystemd', version: '258',
			     description: 'sd-login, from Inix\'s logind')

install_data('org.freedesktop.login1.conf',
	     install_dir: get_option('datadir') / 'dbus-1' / 'system.d')
install_man('logind.8')
