#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-only
# Run inside a disposable Docker-enabled ARM64 guest. Suspend the guest
# between start and check, then resume it in a new host process.
set -eu

state=${KOTUX_PERCPU_TEST_STATE:-/tmp/kotux-percpu-resume}
name_prefix=kotux-percpu-resume
phase=${1:-}

check_container() {
    id=$1
    name=$name_prefix-$id
    pid=$(docker inspect -f '{{.State.Pid}}' "$name")
    test "$pid" = "$(cat "$state/$id.pid")"
    kill -0 "$pid"
    docker exec "$name" /bin/busybox wget -T 8 -qO- \
        http://127.0.0.1:8080/percpu.txt | grep -qx 'percpu-resume'
}

case $phase in
    start)
        image=${2:?Usage: percpu-resume.sh start BUSYBOX_IMAGE}
        test ! -e "$state/ready"
        mkdir -p "$state"
        for id in 1 2 3 4; do
            name=$name_prefix-$id
            docker run -d --network none --name "$name" "$image" \
                /bin/busybox sh -c 'printf "percpu-resume\n" >/percpu.txt; exec /bin/busybox httpd -f -p 8080 -h /'
            docker inspect -f '{{.State.Pid}}' "$name" > "$state/$id.pid"
            check_container "$id"
        done
        sync
        touch "$state/ready"
        echo 'PASS four Docker memory cgroups are ready for save and suspend'
        ;;
    check)
        test -f "$state/ready"
        for id in 1 2 3 4; do
            check_container "$id"
        done
        for id in 1 2 3 4; do
            docker rm -f "$name_prefix-$id"
        done
        sync
        echo 'PASS four original containers survived fresh-process resume and teardown'
        ;;
    *)
        echo 'Usage: percpu-resume.sh start BUSYBOX_IMAGE | check' >&2
        exit 2
        ;;
esac
