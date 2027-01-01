#!/bin/sh
#
# The ports' Python for Meson's python module, building across with
# vm=yes: the SDK's python3 (lang/python, in the port's depends), run
# in the runner's virtual machine (vm-exec.sh), so that what Meson
# learns of it (version, extension suffix, where modules go) is the
# target's.  Meson runs scripts of its own with it, host files that the
# machine does not see: a script named first from outside the build's
# directory (which the machine shares) is copied beside the machine's
# own (VM_DIR's, in the port's work directory) and run from there.
#
#   vm-python.sh [SCRIPT] [ARG ...]
#
set -eu

: "${SDK:?}" "${VM_DIR:?}"
build=$(dirname "$SDK")
if [ $# -gt 0 ] && [ -f "$1" ]; then
	case $1 in
	"$build"/*) ;;
	*)
		dir=$(dirname "$VM_DIR")/vm-python
		mkdir -p "$dir"
		copy=$dir/$(basename "$1")
		cp "$1" "$copy"
		shift
		set -- "$copy" "$@" ;;
	esac
fi
exec sh "$(dirname "$0")/vm-exec.sh" "$SDK/bin/python3" "$@"
