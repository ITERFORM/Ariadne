#!/bin/sh
# `ariadne limbo tune` end to end against tests/fake_llama_server.py: no GPU, no model.
# Not in `make test` (it needs python3 and starts processes); run it with `make tune-probe`.
#
#   main: 262144 and 131072 do not load, 65536 does; then the other draft values; n_max 3 wins
#   afe : fewer than 22 MoE layers on the CPU do not load; 22 is found by a binary search
#
# PATH holds python3 and nothing else of interest (no systemd-run, no nvidia-smi): the AFE model
# starts as a plain child, and nothing here can touch the user's units or card.
set -u
BIN=${BIN:-build/ariadne}
BIN=$(cd "$(dirname "$BIN")" && pwd)/$(basename "$BIN")
ROOT=$(mktemp -d "${DD_TEST_TMP:-build/tmp}/tune-probe.XXXXXX") || exit 2
ROOT=$(cd "$ROOT" && pwd)
HERE=$(cd "$(dirname "$0")" && pwd)
fail=0
ok()   { printf 'ok   %s\n' "$*"; }
bad()  { printf 'FAIL %s\n' "$*"; fail=1; }
check() { if eval "$1"; then ok "$2"; else bad "$2"; fi; }

mkdir -p "$ROOT/bin" "$ROOT/home" "$ROOT/llama/build/bin" "$ROOT/user"
ln -s "$(command -v python3)" "$ROOT/bin/python3"
for t in sh sleep cat sed grep date mkdir cp mv rm ls env nice; do
    p=$(command -v $t) && ln -s "$p" "$ROOT/bin/$t" 2>/dev/null
done
cp "$HERE/fake_llama_server.py" "$ROOT/llama/build/bin/llama-server"
chmod +x "$ROOT/llama/build/bin/llama-server"
: > "$ROOT/model.gguf"; : > "$ROOT/draft.gguf"; : > "$ROOT/afe.gguf"
cp "$HERE/../examples/ariadne/config.yaml" "$ROOT/home/config.yaml"
cat > "$ROOT/home/stack.conf" <<EOF
LLAMA_DIR=$ROOT/llama
MAIN_PROFILE=dense
MAIN_PORT=18080
MAIN_CTX=262144
MAIN_REPO=
MAIN_FILE=$ROOT/model.gguf
MAIN_DRAFT_REPO=
MAIN_DRAFT_FILE=$ROOT/draft.gguf
MAIN_DRAFT_N_MAX=2
MAIN_KV_POOL=4096
AFE_REPO=
AFE_FILE=$ROOT/afe.gguf
AFE_PORT=18888
AFE_HOST=127.0.0.1
AFE_N_CPU_MOE=18
EOF
run() { env -i HOME="$ROOT/user" PATH="$ROOT/bin" DD_HOME="$ROOT/home" MAZEMAKER_DIR="$ROOT/user/.mazemaker" "$BIN" limbo "$@"; }

echo "== tune main"
run tune main --ctx 262144,131072,65536 > "$ROOT/main.out" 2>&1
rc=$?
check "[ $rc -eq 0 ]" "main: tune exits 0"
check "grep -q 'winner: MAIN_CTX=65536 MAIN_DRAFT_N_MAX=3' '$ROOT/main.out'" "main: 65536 and n_max 3 win"
check "grep -q '^MAIN_CTX=65536$' '$ROOT/home/stack.conf'" "main: stack.conf holds MAIN_CTX=65536"
check "grep -q '^MAIN_DRAFT_N_MAX=3$' '$ROOT/home/stack.conf'" "main: stack.conf holds MAIN_DRAFT_N_MAX=3"
check "grep -q '^MAIN_KV_POOL=4096$' '$ROOT/home/stack.conf'" "main: a 65536 context keeps its KV pool"
check "ls '$ROOT'/home/stack.conf.bak-* >/dev/null 2>&1" "main: the old stack.conf was kept"
check "ls '$ROOT'/home/bench/tune-main-*.json >/dev/null 2>&1" "main: the measurements were written"
check "grep -c 'did not run' '$ROOT/main.out' | grep -qx 2" "main: the two contexts that did not load say so"

echo "== tune main --dry-run writes nothing"
before=$(cat "$ROOT/home/stack.conf")
run tune main --ctx 32768 --dry-run > "$ROOT/dry.out" 2>&1
check "[ \"$before\" = \"\$(cat '$ROOT/home/stack.conf')\" ]" "dry-run: stack.conf is untouched"
check "grep -q 'dry-run' '$ROOT/dry.out'" "dry-run: says what it would write"

echo "== a context of 32768 or less gets no KV pool"
run tune main --ctx 32768 > "$ROOT/small.out" 2>&1
check "grep -q '^MAIN_KV_POOL=$' '$ROOT/home/stack.conf'" "small: MAIN_KV_POOL emptied"

echo "== tune afe"
run tune afe > "$ROOT/afe.out" 2>&1
rc=$?
check "[ $rc -eq 0 ]" "afe: tune exits 0"
check "grep -q 'winner: AFE_N_CPU_MOE=22' '$ROOT/afe.out'" "afe: 22 is the fewest MoE layers on the CPU that load"
check "grep -q '^AFE_N_CPU_MOE=22$' '$ROOT/home/stack.conf'" "afe: stack.conf holds AFE_N_CPU_MOE=22"

echo "== setup says where limbo-engine comes from"
# The `limbo` profile needs a limbo-engine tree; one that is missing is named with the command that fetches it,
# not a bare "clone it there". llama.cpp is faked as cloned (its tree has a repository) and built (the fake server).
mkdir -p "$ROOT/llama/.git"
cp "$ROOT/home/stack.conf" "$ROOT/stack.conf.keep"
sed -i 's/^MAIN_PROFILE=.*/MAIN_PROFILE=limbo/' "$ROOT/home/stack.conf"
printf 'LIMBO_DIR=%s\n' "$ROOT/no-limbo-here" >> "$ROOT/home/stack.conf"
run setup > "$ROOT/setup.out" 2>&1
rc=$?
check "[ $rc -eq 1 ]" "setup: a missing limbo-engine tree fails"
check "grep -q 'git clone https://github.com/ITERFORM/Limbo.git $ROOT/no-limbo-here' '$ROOT/setup.out'" "setup: names the public repo and where to clone it"
cp "$ROOT/stack.conf.keep" "$ROOT/home/stack.conf"

echo "== setup finds nvcc off PATH, reads what the tree decided, and builds with it"
# NVIDIA's packages put nvcc in /usr/local/cuda-X.Y/bin, which is not on PATH. Here it is reachable only through CUDA_HOME.
# The fake make answers `cuda-info` as limbo-engine's Makefile does, and records every call.
mkdir -p "$ROOT/cuda/bin" "$ROOT/limbo-tree/.git"
printf '#!/bin/sh\necho "Cuda compilation tools, release 12.8, V12.8.61"\n' > "$ROOT/cuda/bin/nvcc"
chmod +x "$ROOT/cuda/bin/nvcc"
cat > "$ROOT/bin/make" <<EOF
#!/bin/sh
echo "make \$*" >> "$ROOT/make.log"
case " \$* " in
  *" cuda-info "*) cat "$ROOT/cuda-info.txt"; exit 0 ;;
esac
exit 0
EOF
chmod +x "$ROOT/bin/make"
run_cuda() { env -i HOME="$ROOT/user" PATH="$ROOT/bin" CUDA_HOME="$ROOT/cuda" DD_HOME="$ROOT/home" MAZEMAKER_DIR="$ROOT/user/.mazemaker" "$BIN" limbo "$@"; }
sed -i 's/^MAIN_PROFILE=.*/MAIN_PROFILE=limbo/' "$ROOT/home/stack.conf"
printf 'LIMBO_DIR=%s\n' "$ROOT/limbo-tree" >> "$ROOT/home/stack.conf"

printf 'limbo cuda: GPUs sm_89 (nvidia-smi)\nlimbo cuda: building for sm_89 and PTX compute_89\n' > "$ROOT/cuda-info.txt"
: > "$ROOT/make.log"
run_cuda setup > "$ROOT/cuda1.out" 2>&1
check "grep -q 'nvcc 12.8' '$ROOT/cuda1.out' && grep -q '$ROOT/cuda/bin/nvcc' '$ROOT/cuda1.out'" "nvcc: found through CUDA_HOME, its release shown"
check "grep -q 'building for sm_89 and PTX compute_89' '$ROOT/cuda1.out'" "nvcc: what the tree decided is shown"
check "grep -q 'cuda-info NVCC=$ROOT/cuda/bin/nvcc' '$ROOT/make.log'" "nvcc: the tree is asked what it will build, told which nvcc"
check "grep -q 'lib cuda serve-gpu NVCC=$ROOT/cuda/bin/nvcc' '$ROOT/make.log'" "nvcc: the build gets the nvcc that was found"

printf 'limbo cuda: off — every GPU here (sm_75) is below sm_80\n' > "$ROOT/cuda-info.txt"
: > "$ROOT/make.log"
run_cuda setup > "$ROOT/cuda2.out" 2>&1
rc=$?
check "[ $rc -eq 1 ]" "off: a tree that will not build here stops the limbo profile"
check "grep -q 'will not build on this machine' '$ROOT/cuda2.out' && grep -q 'below sm_80' '$ROOT/cuda2.out'" "off: the reason is the tree's own"
check "! grep -q 'serve-gpu' '$ROOT/make.log'" "off: the doomed build is not started"

# Without nvcc anywhere. Only checkable on a host that has none in the places setup looks (this one may).
if [ ! -x /usr/local/cuda/bin/nvcc ] && [ ! -x /opt/cuda/bin/nvcc ] && ! ls /usr/local/cuda-*/bin/nvcc >/dev/null 2>&1; then
    : > "$ROOT/make.log"
    run setup > "$ROOT/cuda3.out" 2>&1
    rc=$?
    check "[ $rc -eq 1 ]" "no nvcc: the limbo profile stops"
    check "grep -q 'needs the CUDA toolkit' '$ROOT/cuda3.out'" "no nvcc: it says what is missing"
    check "[ ! -s '$ROOT/make.log' ]" "no nvcc: nothing is built"
else
    echo "skip no-nvcc case: this host has a CUDA toolkit in a place setup looks"
fi
cp "$ROOT/stack.conf.keep" "$ROOT/home/stack.conf"

echo "== nothing is left running"
check "! ls '$ROOT'/home/run/*.pid >/dev/null 2>&1" "no pid file left behind"
check "! python3 -c \"import socket,sys; [sys.exit(0) for p in (18080,18888) if socket.socket().connect_ex(('127.0.0.1',p))==0]; sys.exit(1)\"" "ports 18080 and 18888 are free"

[ $fail -eq 0 ] && echo "tune probe: all passed" || echo "tune probe: FAILED"
exit $fail
