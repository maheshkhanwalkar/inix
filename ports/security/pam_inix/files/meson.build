# pam_inix: Inix's passwords, for PAM (authd's).
project('pam_inix', 'c', version: '1', license: 'MIT')

pam = meson.get_compiler('c').find_library('pam')
shared_module('pam_inix', 'pam_inix.c', dependencies: pam, name_prefix: '',
	      install: true, install_dir: get_option('libdir') / 'security')
install_man('pam_inix.8')
