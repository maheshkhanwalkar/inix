# Inix's logind: the daemon, logind-run, libseat's backend for it, PAM's
# module, and sd-login (as libsystemd).
project('logind', 'c', version: '1', license: 'MIT')

glib = dependency('glib-2.0')
gio = dependency('gio-unix-2.0')
seat = dependency('libseat')

executable('logind', 'logind.c', dependencies: [glib, gio, seat], install: true,
	   install_dir: get_option('sbindir'))
executable('logind-run', 'logind-run.c', dependencies: [glib, gio], install: true)

# libseat's backend, for a compositor run as its session's user (Weston
# for a login screen): its devices through us (<libseat_backend.h>).
shared_library('seat-logind', 'libseat-logind.c', dependencies: [dependency('dbus-1'), seat],
	       soversion: '1', gnu_symbol_visibility: 'hidden', install: true)

# PAM's module for a login's session (greetd's), as pam_systemd is.
shared_module('pam_logind', 'pam_logind.c', name_prefix: '',
	      dependencies: [dependency('dbus-1'), meson.get_compiler('c').find_library('pam')],
	      install: true, install_dir: get_option('libdir') / 'security')

libsystemd = shared_library('systemd', 'sd-login.c', version: '0.41.0', soversion: '0',
			    install: true)
install_headers('sd-login.h', subdir: 'systemd')
import('pkgconfig').generate(libsystemd, name: 'libsystemd', version: '258',
			     description: 'sd-login, from Inix\'s logind')

install_data('org.freedesktop.login1.conf',
	     install_dir: get_option('datadir') / 'dbus-1' / 'system.d')
install_man('logind.8', 'pam_logind.8')
