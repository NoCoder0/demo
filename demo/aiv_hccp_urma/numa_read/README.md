# NPU 2 单核 READ 对照实验

2026-12-24 在 Atlas 850E 的物理 NPU 2 上实测。设备是 Ascend 950DT，CANN 9.2.1，Host 有两个 CPU 插槽。NPU 2 亲和 CPU 1 的 NUMA 3。CPU 0 的 NUMA 1 作为远端内存节点。插槽号和逻辑 CPU 编号从 0 开始。

## 实测

NPU 2 固定使用 `udmac0d0e2`、`::200:10:0:df66:4106`、index 0。主线程固定在逻辑 CPU 288。A、B 的 Host EID 为 `::7f:400:10:0:df6a:cb06`，C 为 `::3f:400:10:0:df68:cb06`，均为 index 0。

| 组 | Host UDMA | Host 内存 | 4 KiB READ | 计时次数 | 均值 µs | P50 µs | P95 µs | 有效 GB/s |
| --- | --- | --- | --- | ---: | ---: | ---: | ---: | ---: |
| A | CPU 1 · udmac1d1e4 | CPU 1 · NUMA 3 | 通过 | 20 | 395.00 | 392.93 | 409.18 | 13.605 |
| B | CPU 1 · udmac1d1e4 | CPU 0 · NUMA 1 | 通过 | 20 | 399.58 | 396.26 | 415.84 | 13.449 |
| C | CPU 0 · udmac0d1e4 | CPU 0 · NUMA 1 | CQE 0x02020006 | 0 | — | — | — | — |

**CPU 0 上的内存可由 CPU 1 上的 UDMA 提供给 NPU 2 读取。** A、B 的均值相差 4.58 µs，B 高 1.16%。按 A、B、B、A 顺序，各轮均值为 393.75、403.95、395.21、396.25 µs。两轮差值方向不同，机器有 vLLM 进程共享，不能把 1.16% 当成稳定的跨 NUMA 开销。工作集重复读取，页归属能确认，未测 CPU 缓存命中或跨插槽总线流量。

**C 的失败发生在第一条 READ。** 两端 CTP 查询、Host 内存注册和 NPU 端导入 Host Jetty 均已完成。相同参数复现两次，CQE 均为 `0x02020006`，`status=0x02`、`substatus=0x02`。HCOMM 的 `src/coll_communicator_mgr/dfx/taskException/aicpu/hcclCommTaskExceptionLite.cc` 中 `GetUbCqeSubStatusDesc` 将此组合解为本地访问错误。该错误本身无法区分具体路由或访问限制。未对失败路径批量提交。

附加单次 4 KiB 对照均将源内存放在 NUMA 1。

| 变化 | 结果 |
| --- | --- |
| 主线程改绑逻辑 CPU 96，分别重复 B、C | B 通过，C 同样失败 |
| Host 改用 CPU 1 的 udmac1d1e3 或 udmac1d1e6 的端口组 EID | 两者均通过 |
| Host 改用 CPU 0 的 udmac0d1e6 的端口组 EID | 同样失败 |
| 保留 C 的 Host，NPU 2 改用 die 1 端口 0 的 `::40:200:10:0:df66:5106` | 同样失败 |
| 保留 C 的 Host，NPU 2 改用 die 1 端口 2 的 `::42:500:10:0:df66:5302` | 同样失败 |

`atlas_850_1.json` 将 NPU 2 的 1/2 连到 NPU 6 的 1/2。A、B 四个窗口内，NPU 2 的 0/0 上 `ub_umoc_ctph_cnt_rx` 每个窗口增加 143153 至 147797，1/2 的同一计数增量均为 0。C 复测及切换至 1/2 的单条测试中，1/2 的收发 CTP 计数增量也都是 0。计数窗口包含初始化、HBM 回读和共享负载。这些结果支持 A、B 使用同一 Host 侧入口，未观察到经 NPU 6 中转成功的传输。计数无法还原完整逐跳路径，也不能外推到所有 EID 或其他固件。

## 计时和正确性

- 2026-12-25 更新了共用的 HBM 分配逻辑。NPU 端通过 SVM 查询 HBM 凭据，CPU 端仍用 liburma 显式注册普通内存。另用空闲的物理 NPU 0 读取 CPU 1 的 NUMA 3 内存，单条 4 KiB READ 通过，CQE 状态为 0，回读数据和哨兵正确。复测使用 `./bench read 0 ::200:10:0:df66:106 udmac1d1e2 ::7f:200:10:0:df6a:cb06 288 3`，在映射了 `davinci0` 和 `uburma/udmac1d1e2` 的容器中从 `numa_read/smoke` 运行。上方 NPU 2 的 A/B/C 计时保留原始结果。
- `bench.cpp` 用 liburma 注册只读 Host 源区并创建 Jetty，NPU 端用 HCCP 创建队列、导入 Host Jetty。单个 AIV 核使用原有 `kernel/udma.cpp`，每批 128 条，连续提交，全部 64 个 CQE 完成后返回。
- 单轮 8192 × 656 B，有效数据 5,373,952 B。Host 源步长 2048 B，HBM 目标步长 1024 B。仅首次写入线程切换到 CPU 288 或 96。用 `/proc/self/numa_maps` 在注册前后和成功结束时检查源区的全部 4096 个 4 KiB 页。若位置不符则终止。
- 每轮建链后预热 2 次，计时 10 次，相邻调用间额外等待 250 ms。ACL 事件只包围 kernel。每次重置目标区，计时后核对 CQE、回读内容和块间填充，退出时还检查末尾保护区和 Host 源区。带宽为有效字节数除以平均事件耗时，按十进制 GB/s 计。P95 使用向上取整的秩，未剔除样本。
- 共享测试期间只映射物理 NPU 2，容器内逻辑 ID 为 0。每组开始前核对利用率和剩余 HBM。进程显存采样最大值为 316 MB。每个间隔只启动一次 READ，实际传输为短时突发，间隔和校验都在计时之外。
- 所有临时容器均已删除。结束约 3 分钟后，NPU 2 只列出原有 vLLM 进程，其显存仍为 83923 MB。整卡 HBM 从最初 88815 MB 变为 89000 至 89001 MB。约 185 MB 的差额无法从进程列表归因。未重置共享设备。

## 复现

以下命令在测试机 Linux 仓库的 `demo/aiv_hccp_urma` 目录执行。传入匹配版本的 HCCP 头文件路径。EID、NUMA 节点和设备名均需按机器手工指定。先确认 NPU 2 的负载允许执行。

```bash
set -euo pipefail
export HCCP_INC=/path/to/hcomm/src/base_comm/resources/hccp/inc/network
test -f "$HCCP_INC/hccp_ctx.h"
image=quay.io/ascend/vllm-ascend:v0.34.0rc1-a5-openeuler
cann=/usr/local/Ascend/cann-9.2.1
npu-smi info -t usages -i 2
cid=$(docker run -d --rm --pull never --network none --security-opt no-new-privileges \
    --ulimit core=0 --ulimit memlock=-1:-1 --pids-limit 128 \
    --device=/dev/davinci2 --device=/dev/davinci_manager --device=/dev/hisi_hdc \
    --device=/dev/uburma/udmac1d1e4 --device=/dev/uburma/udmac0d1e4 --device=/dev/ummu/tid \
    -v /usr/local/Ascend/driver:/usr/local/Ascend/driver:ro -v "$cann:$cann:ro" \
    -v /etc/ascend_install.info:/etc/ascend_install.info:ro \
    -w /work --entrypoint /bin/sleep "$image" 1800)
trap 'docker stop -t 2 "$cid" >/dev/null' EXIT
docker exec "$cid" mkdir -p /work/{aiv_hccp_urma,include/network,read_bench}
docker cp "$HCCP_INC/." "$cid:/work/include/network/"
docker cp ../read_bench/read_bench.h "$cid:/work/read_bench/"
for part in Makefile host common kernel numa_read; do
    docker cp "$part" "$cid:/work/aiv_hccp_urma/"
done

inside() {
    docker exec -i "$cid" bash --noprofile --norc -c '
        set -eo pipefail
        export LD_LIBRARY_PATH=/usr/local/Ascend/driver/lib64/common:/usr/local/Ascend/driver/lib64/driver:/usr/local/Ascend/driver/lib64
        source /usr/local/Ascend/cann-9.2.1/set_env.sh
        export HCCP_INC=/work/include/network ASCEND_PROCESS_LOG_PATH=/work/logs
        export AIV_WARMUP=2 AIV_SAMPLES=10 AIV_GAP_MS=250
        mkdir -p /work/logs
        cd /work/aiv_hccp_urma
        exec "$@"
    ' bash "$@"
}
inside make -s -B -f numa_read/Makefile -j2
npu_eid=::200:10:0:df66:4106
group_a=(udmac1d1e4 ::7f:400:10:0:df6a:cb06 288 3)
group_b=(udmac1d1e4 ::7f:400:10:0:df6a:cb06 96 1)
group_c=(udmac0d1e4 ::3f:400:10:0:df68:cb06 96 1)
trial() {
    local dir=$1
    shift
    local usage
    usage=$(LC_ALL=C timeout 15 npu-smi info -t usages -i 2)
    awk -F: '/Aicore Usage|Aivector Usage|HBM Bandwidth Usage|NPU Utilization|Aicube Usage/ {rates++; if ($2+0>4) bad=1}
             /HBM Usage Rate/ {mem++; if ($2+0>93) bad=1}
             END {exit bad || rates!=5 || mem!=1}' <<<"$usage" || return 92
    inside bash -c 'cd "$1" || exit 1; shift; exec timeout -k 5 85 taskset -c 288 ./bench "$@"' \
        bash "$dir" read 2 "$npu_eid" "$@"
}
trial numa_read/smoke "${group_a[@]}"
trial numa_read/smoke "${group_b[@]}"
trial numa_read/smoke "${group_c[@]}" || echo "C 未通过，查看 CQE 或负载检查结果"
trial numa_read "${group_a[@]}" | tee A1.txt
trial numa_read "${group_b[@]}" | tee B1.txt
trial numa_read "${group_b[@]}" | tee B2.txt
trial numa_read "${group_a[@]}" | tee A2.txt
```

只做 Host 端检查时，进入容器的 `/work/aiv_hccp_urma/numa_read` 目录，使用 `./bench host 2 NPU_EID HOST_DEVICE HOST_EID TOUCH_CPU NODE`。此模式不调用 ACL 初始化或启动 AIV。额外端口组对照需把相应的 Host UDMA 设备映射进容器。采集端口增量可在每次试验前后于容器内调用 `/usr/local/Ascend/driver/tools/hccn_tool -g -stat -i 0 -u DIE -p PORT`。
