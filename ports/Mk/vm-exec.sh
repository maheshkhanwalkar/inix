#!/bin/sh
#
# Run an Inix program from a port's build, as if here: in a virtual
# machine running Inix (Meson's exe_wrapper, for the ports whose builds
# run what they build: a recipe's vm=yes, see port.sh).
#
#   vm-exec.sh PROGRAM [ARG ...]     run it, in the current directory
#   vm-exec.sh -s                    stop the virtual machine
#
# The machine boots the runner's image (VM_RUNNER/disk.img, which
# inix.image.mk makes: the base system, nothing of /local) on QEMU, the
# first time it is wanted, and runs until stopped; VM_DIR is its own
# directory, where its jobs are passed.  The build's directory (the O=
# of make, the SDK and the ports' work directories in it) is shared
# with it by 9P, at the same path, so the program, its arguments and
# the current directory name the same files there; the SDK's libraries
# (the port's depends) are found by LD_LIBRARY_PATH.  A job is a
# directory of VM_DIR/jobs (see vm-jobs.sh, the machine's side), run in
# / if the current directory is not the build's (Meson's checks run from
# make's, with the program named by its whole path); what it printed
# comes back once it is done (its standard output, then its error), and
# its exit status is ours.  Its standard input is empty, and of the
# environment only these are passed: LD_LIBRARY_PATH, LANG and LC_*,
# GLib's (G_*, GI_*, GIO_*), and the names VM_ENV lists.
#
set -u

: "${VM_RUNNER:?no runner image (VM_RUNNER)}" "${VM_DIR:?no directory (VM_DIR)}" "${SDK:?}"
jobs=$VM_DIR/jobs

running() {
	[ -f "$VM_DIR/qemu.pid" ] && kill -0 "$(cat "$VM_DIR/qemu.pid")" 2>/dev/null
}

stop() {
	running && kill "$(cat "$VM_DIR/qemu.pid")"
	rm -f "$VM_DIR/qemu.pid" "$VM_DIR/ready"
}

# Boot it, if not up: one at a time (under the lock), waiting until it
# takes jobs.
start() {
	mkdir -p "$VM_DIR"
	exec 9> "$VM_DIR/lock"
	flock 9
	if ! running || [ ! -f "$VM_DIR/ready" ]; then
		stop
		rm -rf "$jobs" && mkdir -p "$jobs"
		cp "$VM_RUNNER/vars.fd" "$VM_DIR/vars.fd"
		# (Not holding the lock: QEMU stays, in the background.)
		sh "$VM_RUNNER/qemu.sh" "$VM_DIR" 9>&- || { echo "vm-exec: QEMU did not start" >&2; exit 125; }
		i=0
		while [ ! -f "$VM_DIR/ready" ]; do
			if ! running || [ $i -ge 1200 ]; then
				echo "vm-exec: the machine did not come up (see $VM_DIR/console.log)" >&2
				stop
				exit 125
			fi
			sleep 0.1
			i=$((i + 1))
		done
	fi
	exec 9>&-
}

# A word quoted for the shell.
quote() {
	printf "'%s'" "$(printf '%s' "$1" | sed "s/'/'\\\\''/g")"
}

if [ "${1:-}" = -s ]; then
	stop
	exit 0
fi
[ $# -gt 0 ] || { echo "usage: vm-exec.sh program [arg ...]" >&2; exit 2; }
start

job=$(mktemp -d "$jobs/XXXXXX")
{
	printf 'cd %s 2>/dev/null || cd /\n' "$(quote "$PWD")"
	for name in $(env | sed -n 's/^\([A-Za-z_][A-Za-z0-9_]*\)=.*/\1/p') ${VM_ENV:-}; do
		case $name in
		LD_LIBRARY_PATH|LANG|LC_*|G_*|GI_*|GIO_*) ;;
		*) case " ${VM_ENV:-} " in *" $name "*) ;; *) continue ;; esac ;;
		esac
		eval "value=\${$name-}"
		printf 'export %s=%s\n' "$name" "$(quote "$value")"
	done
	printf 'export LD_LIBRARY_PATH=${LD_LIBRARY_PATH:+$LD_LIBRARY_PATH:}%s\n' "$(quote "$SDK/lib")"
	printf 'exec'
	for arg; do
		printf ' %s' "$(quote "$arg")"
	done
	printf '\n'
} > "$job/cmd"
mv "$job" "$job.job"

# Wait for it to be done (or the machine to go).
run=$job.run
while [ ! -f "$run/status" ]; do
	if ! running; then
		echo "vm-exec: the machine stopped (see $VM_DIR/console.log)" >&2
		exit 125
	fi
	sleep 0.02
done
cat "$run/out"
cat "$run/err" >&2
status=$(cat "$run/status")
rm -rf "$run"
exit "$status"
