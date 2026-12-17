#!/usr/bin/env bash
#
# Проверка приёма сигналов печати и защиты от дублей, без Windows и принтера.
# Имитатор запускается с --sim: держит буфер и настройки, сам присылает AA, AB, AE.
#
#     tools/test-events.sh
#     PORT=8012 tools/test-events.sh
#
set -uo pipefail
cd "$(dirname "$0")/.."

PORT=${PORT:-8012}
CXX=${CXX:-g++}
OUT=build/protocol-test
mkdir -p "$OUT"

"$CXX" -std=c++17 -Wall -Wextra -Wno-unknown-pragmas \
    -D_WIN32 -D'__declspec(x)=' -D'__stdcall=' \
    -I tools/stubs -I include -I src \
    src/TIJPrinter.cpp tools/stubs/posix_winsock.cpp tools/test_events.cpp \
    -o "$OUT/test_events" || exit 1

FAIL=0
run() {  # имя  режим-теста  аргументы-имитатора...
    local name=$1 mode=$2; shift 2
    echo "=== $name ==="
    python3 tools/mock_printer.py --port "$PORT" --once --sim "$@" > "$OUT/mock-$mode.log" 2>&1 &
    local mock=$!
    sleep 0.5
    "$OUT/test_events" "$PORT" "$mode" || FAIL=1
    wait $mock 2>/dev/null || true
    echo
}

run "1. Сигналы AA/AB/AE, кадры склеены"          signals --buffer-size 3 --drain-ms 150
run "2. Сигналы AA/AB/AE, кадр AE разорван"        signals --buffer-size 3 --drain-ms 150 --fragment
run "3. Режим «Отклонить»: повтор при 0x43, без дублей" retry --buffer-size 2 --drain-ms 300
run "4. Режим «Принимать»: повтора нет"            receive --buffer-size 2

n=$(grep -c "1D " "$OUT/mock-receive.log" || true)
if [ "$n" -eq 3 ]; then
    echo "режим «Принимать»: на принтер ушло ровно 3 команды 1D, дубля нет"
else
    echo "режим «Принимать»: на принтер ушло $n команд 1D, ожидалось 3"; FAIL=1
fi

[ "$FAIL" -eq 0 ] && echo "ИТОГ: всё прошло" || echo "ИТОГ: есть ошибки"
exit $FAIL
