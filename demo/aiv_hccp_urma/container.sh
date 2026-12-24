#!/usr/bin/env bash
# This preset maps physical NPUs 0/1 and their HDC ports on the tested 950DT host.
set -euo pipefail
cd "$(dirname "$0")"
image=${IMAGE:-quay.io/ascend/vllm-ascend:v0.34.0rc1-a5-openeuler}
cann=/usr/local/Ascend/cann-9.2.1
headers=${HCCP_INC:-include/network}
if [[ ! -f $headers/hccp_ctx.h ]]; then
    headers=${HCOMM_SRC:-../../../hcomm}/src/base_comm/resources/hccp/inc/network
fi
[[ -f $headers/hccp_ctx.h ]] || { echo "Set HCCP_INC to the HCCP network headers" >&2; exit 2; }
idle=$(timeout -k 3 25 npu-smi info)
for id in 0 1; do
    grep -Eq "No running processes found in NPU $id[[:space:]]" <<< "$idle" ||
        { echo "Physical NPU $id unavailable or busy" >&2; exit 92; }
done

# Copy code into the temporary container's own filesystem. No writable host mounts.
cid=$(docker run --rm --pull never -d --network none --security-opt no-new-privileges \
    --pids-limit 1024 --shm-size=512m --ulimit core=0 --ulimit memlock=-1:-1 \
    --device=/dev/davinci0 --device=/dev/davinci1 --device=/dev/davinci_manager --device=/dev/hisi_hdc \
    --device=/dev/uburma/udmac1d1e2 --device=/dev/uburma/udmac1d1e3 --device=/dev/ummu/tid \
    -v /usr/local/Ascend/driver:/usr/local/Ascend/driver:ro -v "$cann:$cann:ro" \
    -v /usr/local/sbin/npu-smi:/usr/local/sbin/npu-smi:ro \
    -v /etc/ascend_install.info:/etc/ascend_install.info:ro \
    -w /work --entrypoint /bin/sleep "$image" 3600)
trap 'docker stop -t 2 "$cid" >/dev/null' EXIT
docker exec "$cid" mkdir -p /work/include/network
docker cp "$headers/." "$cid:/work/include/network/"
if [[ ${1:-} == --read-bench ]]; then
    for dir in aiv_hccp_urma 2.1.1_aiv_direct_pipeline read_bench; do
        docker exec "$cid" mkdir -p "/work/$dir"
    done
    for item in aiv_hccp_urma/{host,kernel,common,Makefile} 2.1.1_aiv_direct_pipeline/{host,kernel,Makefile} \
                read_bench/{run.sh,read_bench.h,summarize.py}; do
        docker cp "../$item" "$cid:/work/${item%/*}/"
    done
    docker exec -e EID0="${EID0:-}" -e EID1="${EID1:-}" -e AIV_WARMUP -e AIV_SAMPLES \
        "$cid" /bin/bash --noprofile --norc read_bench/run.sh
    if [[ -n ${BENCH_CSV:-} ]]; then
        docker cp "$cid:/work/results/samples.csv" "$BENCH_CSV"
    fi
    exit 0
fi
for item in host kernel common Makefile validate.sh; do
    docker cp "$item" "$cid:/work/"
done
if (( $# == 0 )); then set -- bash validate.sh 0 1; fi
docker exec -e EID0="${EID0:-}" -e EID1="${EID1:-}" "$cid" /bin/bash --noprofile --norc -c '
    umask 077
    source /usr/local/Ascend/cann-9.2.1/set_env.sh || exit 1
    export ASCEND_PROCESS_LOG_PATH=/work/logs
    mkdir -p "$ASCEND_PROCESS_LOG_PATH"
    make -s -j2 || exit 1
    exec "$@"
' bash "$@"
