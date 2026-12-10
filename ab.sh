#!/bin/bash
# 统一 HTTP 压测脚本
#   默认：每请求一条新 TCP 连接（短连接，会产生 TIME_WAIT）
#   -k/--keepalive：一个 worker 内复用同一条 TCP 连接串行发多条请求
#   -v/--verbose：运行中实时刷新进度，汇总里附每个 worker 的连接数
#
# 两种模式共用 curl -w '%{http_code} %{time_total} %{num_connects}' 统计口径。

CONCURRENCY=10
TOTAL_REQUESTS=100
MAX_TIME=0
KEEPALIVE=0
VERBOSE=0
URL=""

usage() {
    cat <<EOF
Usage: $0 -c <concurrency> -n <total_requests> [-T seconds] [-k|--keepalive] [-v|--verbose] <url>

  -c, --concurrency N  并发 worker 数（默认 10）
  -n, --requests N     总请求数（默认 100）
  -T, --timeout N      单 worker 总超时秒数，0=不限（默认 0）
  -k, --keepalive      复用 TCP 连接；不开则每请求一条新连接
  -v, --verbose        实时刷新进度（完成数/连接数），汇总附 worker 明细
  -h, --help           显示帮助

Examples:
  $0 -c 10 -n 1000 http://192.168.1.1/index.html
  $0 -c 10 -n 1000 --keepalive --verbose http://192.168.1.1/index.html
EOF
    exit 1
}

# 手动解析，支持 -k / --keepalive 等长短选项
while [ $# -gt 0 ]; do
    case "$1" in
        -c|--concurrency) [ $# -ge 2 ] || usage; CONCURRENCY="$2"; shift 2 ;;
        -n|--requests)    [ $# -ge 2 ] || usage; TOTAL_REQUESTS="$2"; shift 2 ;;
        -T|--timeout)     [ $# -ge 2 ] || usage; MAX_TIME="$2"; shift 2 ;;
        -k|--keepalive)   KEEPALIVE=1; shift ;;
        -v|--verbose)     VERBOSE=1; shift ;;
        -h|--help)        usage ;;
        --)               shift; break ;;
        -*)               usage ;;
        *)                [ -z "$URL" ] && URL="$1"; shift ;;
    esac
done

[ -z "$URL" ] && usage
[[ "$CONCURRENCY" =~ ^[0-9]+$ ]] && [ "$CONCURRENCY" -gt 0 ] || usage
[[ "$TOTAL_REQUESTS" =~ ^[0-9]+$ ]] && [ "$TOTAL_REQUESTS" -gt 0 ] || usage

OUTDIR=$(mktemp -d "${TMPDIR:-/tmp}/abbench.XXXXXX") || exit 1
trap 'rm -rf -- "$OUTDIR"' EXIT

SAFE_URL=$(printf '%s' "$URL" | sed 's/"/\\"/g')

echo "压测地址:      $URL"
echo "模式:          $([ "$KEEPALIVE" -eq 1 ] && echo 'keepalive（连接复用）' || echo '短连接（每请求一条 TCP）')"
echo "并发 worker:   $CONCURRENCY"
echo "总请求数:      $TOTAL_REQUESTS"

run_worker() {
    local wid=$1 count=$2
    local out="$OUTDIR/res.$wid"
    local cfg="$OUTDIR/cfg.$wid"
    local j

    : > "$out"

    if [ "$KEEPALIVE" -eq 1 ]; then
        # 一个 curl 进程内串行发 count 条请求，同 host 复用同一条连接。
        : > "$cfg"
        for ((j = 0; j < count; j++)); do
            # -o 只作用于第一条 URL，必须给每条都配 output，
            # 否则响应体会打到 stdout 混进 -w 的统计行。
            printf 'output = "/dev/null"\nurl = "%s"\n' "$SAFE_URL" >> "$cfg"
        done
        # --noproxy '*' 必须加：环境里有 HTTP_PROXY 时，curl 8.x 在 --config
        # 多 URL 的场景下从第 2 条起会切成代理风格请求行（GET http://host/path
        # + Proxy-Connection），普通 HTTP 服务器回 400，表现为每连接第 2 条
        # 必失败、连接数恰好等于请求数的一半。
        stdbuf -oL curl -s -o /dev/null \
             --http1.1 \
             --noproxy '*' \
             -H 'Connection: keep-alive' \
             --connect-timeout 5 \
             --max-time "$MAX_TIME" \
             -w '%{http_code} %{time_total} %{num_connects}\n' \
             --config "$cfg" \
             >> "$out" 2> "$OUTDIR/err.$wid"
    else
        # 每条请求独立 curl 进程 = 独立 TCP 连接（原 ab.sh 语义）。
        # 这里不用 stdbuf：每条都是独立进程，退出时 stdout 自动 flush，
        # 加 stdbuf 只是多一层 LD_PRELOAD，实测拖慢约 11%。
        for ((j = 0; j < count; j++)); do
            curl -s -o /dev/null \
                 --http1.1 \
                 --noproxy '*' \
                 -H 'Connection: close' \
                 --connect-timeout 5 \
                 --max-time "$MAX_TIME" \
                 -w '%{http_code} %{time_total} %{num_connects}\n' \
                 "$URL" \
                 >> "$out" 2>> "$OUTDIR/err.$wid"
        done
    fi
}

BASE=$(( TOTAL_REQUESTS / CONCURRENCY ))
REM=$(( TOTAL_REQUESTS % CONCURRENCY ))

START_MS=$(date +%s%3N)
PIDS=()
for ((i = 0; i < CONCURRENCY; i++)); do
    CNT=$BASE
    [ "$i" -lt "$REM" ] && CNT=$((CNT + 1))
    [ "$CNT" -eq 0 ] && continue
    run_worker "$i" "$CNT" &
    PIDS+=("$!")
done

MON=""
if [ "$VERBOSE" -eq 1 ]; then
    # 实时监视：写到 stderr，和 stdout 的最终汇总分开。
    # 后台子 shell 里 process substitution 的 fd 会失效，用命令替换 + set --。
    (
        while [ ! -f "$OUTDIR/done" ]; do
            set -- $(cat "$OUTDIR"/res.* 2>/dev/null | awk '{n++; c+=$3} END {print n+0, c+0}')
            printf '\r[实时] 完成 %d/%d 请求, 新建 TCP 连接 %d   ' \
                   "${1:-0}" "$TOTAL_REQUESTS" "${2:-0}" >&2
            sleep 0.5
        done
        printf '\n' >&2
    ) &
    MON=$!
fi

if [ ${#PIDS[@]} -gt 0 ]; then
    wait "${PIDS[@]}"
fi
: > "$OUTDIR/done"
[ -n "$MON" ] && wait "$MON"
END_MS=$(date +%s%3N)

# 汇总：每个 res.* 行 = http_code time_total num_connects
cat "$OUTDIR"/res.* 2>/dev/null > "$OUTDIR/all"
TOTAL=$(wc -l < "$OUTDIR/all")
OK=$(awk '$1 >= 200 && $1 < 300 {n++} END {print n+0}' "$OUTDIR/all")
FAILED=$(( TOTAL - OK ))
CONNS=$(awk '{s += $3} END {print s+0}' "$OUTDIR/all")
AVG=$(awk '{s += $2; n++} END {if(n) printf "%.3f", s/n}' "$OUTDIR/all")
MIN=$(awk 'NR==1 {m=$2} $2<m {m=$2} END {printf "%.3f", m}' "$OUTDIR/all")
MAX=$(awk '{if($2>m) m=$2} END {printf "%.3f", m}' "$OUTDIR/all")
WALL=$(awk -v s="$START_MS" -v e="$END_MS" 'BEGIN {printf "%.3f", (e-s)/1000}')
QPS=$(awk -v n="$TOTAL" -v t="$WALL" 'BEGIN {if(t>0) printf "%.2f", n/t; else print 0}')
if [ "$TOTAL" -gt 0 ]; then
    REUSE=$(awk -v c="$CONNS" -v n="$TOTAL" 'BEGIN {printf "%.1f", (1-c/n)*100}')
else
    REUSE="0.0"
fi

echo "-------------------------------"
echo "实际请求数:    $TOTAL"
echo "成功(2xx):     $OK"
echo "失败:          $FAILED"
echo "TCP 连接数:    $CONNS  （-worker 数 $CONCURRENCY，keepalive 下越少越好）"
echo "连接复用率:    ${REUSE}%"
echo "总耗时（秒）:  $WALL"
echo "平均响应:      ${AVG} 秒"
echo "最快响应:      ${MIN} 秒"
echo "最慢响应:      ${MAX} 秒"
echo "QPS（近似）:   $QPS"
if [ "$VERBOSE" -eq 1 ]; then
    echo "每个 worker（请求数 / 新建连接数）:"
    for ((i = 0; i < CONCURRENCY; i++)); do
        [ -f "$OUTDIR/res.$i" ] || continue
        wn=$(awk 'END {print NR+0}' "$OUTDIR/res.$i")
        cn=$(awk '{c += $3} END {print c+0}' "$OUTDIR/res.$i")
        printf '  worker %-2d  %4d / %d\n' "$i" "$wn" "$cn"
    done
fi
echo "-------------------------------"

if [ "$FAILED" -gt 0 ]; then
    echo "错误样本（前 5 行）:"
    grep -v -E '^2[0-9][0-9] ' "$OUTDIR/all" | head -5
fi
for f in "$OUTDIR"/err.*; do
    [ -s "$f" ] && { echo "curl stderr（$(basename "$f")）:"; head -3 "$f"; break; }
done

if [ "$FAILED" -gt 0 ]; then
    exit 1
fi
if [ "$KEEPALIVE" -eq 1 ] && [ "$CONNS" -gt "$CONCURRENCY" ]; then
    exit 1
fi
exit 0
