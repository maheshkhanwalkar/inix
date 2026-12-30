#!/bin/sh
#
# The ports' runner virtual machine's side of vm-exec.sh: run the jobs
# put in DIR/jobs, a directory each (NAME.job, a script 'cmd' in it).
#
#   vm-jobs.sh DIR
#
# A job is taken by renaming it NAME.run, which only one taker wins; it
# runs with its standard output and error in out and err, and its exit
# status, once done, in status (written, then renamed: whole when seen).
# DIR/ready says we are taking jobs.  svcd starts us (/etc/svc.conf of
# the runner's image, inix.ports.mk), once the shares are mounted.
#
dir=$1
[ -d "$dir/jobs" ] || exit 1
touch "$dir/ready"
while :; do
	for j in "$dir"/jobs/*.job; do
		[ -d "$j" ] || continue
		r=${j%.job}.run
		mv "$j" "$r" 2>/dev/null || continue
		(
			cd "$r" || exit
			sh ./cmd > out 2> err < /dev/null
			echo $? > status.new
			mv status.new status
		) &
	done
	sleep 0.05
done
