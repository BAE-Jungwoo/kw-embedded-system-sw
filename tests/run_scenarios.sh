#!/usr/bin/env bash
# ATM 시뮬레이터 시나리오 테스트 (Windows Git Bash + Visual Studio 2022 + C:\SOFTWARE\uCOS-II)
# 사용법: bash tests/run_scenarios.sh [--slow]
#   --slow : 1분 주기 일일 사용액 초기화(ResetTask) 시나리오까지 실행 (약 70초 추가)
set -u

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
SRC="$ROOT/[FINAL]2019202084_배정우"
VSDEVCMD="${VSDEVCMD:-C:\\Program Files\\Microsoft Visual Studio\\2022\\Community\\Common7\\Tools\\VsDevCmd.bat}"
WORK="$(mktemp -d)"
SLOW=0
[ "${1:-}" = "--slow" ] && SLOW=1

PASS=0
FAIL=0
FAILED_NAMES=""

# 시나리오 공통 데이터: 계좌 123456(PIN 2345, 잔액 100000, 한도 100000), 012345(잔액 50000)
ACCOUNTS_BASE='012345 UserA 50000 100000 0 1234
123456 UserB 100000 100000 0 2345
234567 UserC 150000 100000 0 3456'
CARD_MAP='00000000 012345
11111111 123456
22222222 234567'
CARD_OK='11111111 202711'

build() {
    mkdir -p "$WORK/build"
    cp "$SRC"/*.c "$SRC"/*.h "$SRC"/*.H "$SRC/makefile" "$WORK/build/" 2>/dev/null
    cat > "$WORK/build.bat" <<EOF
@echo off
call "$VSDEVCMD" -arch=x86 >nul
cd /d "%~1"
nmake -nologo -f makefile
EOF
    cmd //c "$(cygpath -w "$WORK/build.bat")" "$(cygpath -w "$WORK/build")" > "$WORK/build.log" 2>&1
    if [ ! -f "$WORK/build/ATM_machine.exe" ]; then
        iconv -f cp949 -t utf-8 "$WORK/build.log" 2>/dev/null || cat "$WORK/build.log"
        echo "빌드 실패"
        exit 1
    fi
    echo "빌드 경고:"
    iconv -f cp949 -t utf-8 "$WORK/build.log" 2>/dev/null | grep -i "warning" | sed 's/^/  /'
}

# run <이름> <카드줄> <입력> <제한시간(초)> [계좌데이터]
run() {
    local name="$1" card="$2" input="$3" secs="$4" accounts="${5:-$ACCOUNTS_BASE}"
    local d="$WORK/$name"
    mkdir -p "$d"
    cp "$WORK/build/ATM_machine.exe" "$d/"
    printf '%s\n' "$accounts" > "$d/accounts.txt"
    printf '%s\n' "$CARD_MAP" > "$d/card_map.txt"
    printf '%s\n' "$card" > "$d/cards.txt"
    ( cd "$d" && printf '%b' "$input" | timeout "$secs" ./ATM_machine.exe > out.raw 2>&1; echo $? > exit.code )
    iconv -f cp949 -t utf-8 "$d/out.raw" > "$d/out.txt" 2>/dev/null || cp "$d/out.raw" "$d/out.txt"
    [ -f "$d/log.txt" ] && { iconv -f cp949 -t utf-8 "$d/log.txt" > "$d/log.utf8" 2>/dev/null || cp "$d/log.txt" "$d/log.utf8"; }
    touch "$d/log.utf8"
    CUR="$d"
}

field() { awk -v a="$1" -v c="$2" '$1==a {print $c}' "$CUR/accounts.txt" | tr -d '\r'; }
count() { grep -c -- "$1" "$CUR/$2" 2>/dev/null || true; }

check() {
    local name="$1" cond="$2" msg="$3"
    if eval "$cond"; then
        PASS=$((PASS + 1)); echo "  [통과] $name: $msg"
    else
        FAIL=$((FAIL + 1)); FAILED_NAMES="$FAILED_NAMES $name"; echo "  [실패] $name: $msg  (출력: $CUR/out.txt)"
    fi
}

build
echo "시나리오 실행 (작업 폴더: $WORK)"

run T01_negative_withdraw "$CARD_OK" '2345\n1\n-50000\n' 9
check T01 '[ "$(field 123456 3)" = 100000 ]' "음수 출금 거절, 잔액 100000 유지 (현재 $(field 123456 3))"

run T02_negative_transfer "$CARD_OK" '2345\n4\n012345\n-30000\n' 9
check T02 '[ "$(field 012345 3)" = 50000 ] && [ "$(field 123456 3)" = 100000 ]' "음수 이체 거절, 상대 잔액 50000 유지 (현재 $(field 012345 3))"

run T03_nonnumeric_deposit "$CARD_OK" '2345\n2\nabc\n' 9
check T03 '[ "$(field 123456 3)" = 100000 ]' "숫자가 아닌 입금액 거절, 잔액 100000 유지 (현재 $(field 123456 3))"

run T04_invalid_menu "$CARD_OK" '2345\n9\n' 9
check T04 '[ "$(count "상태.*실패" log.utf8)" -ge 1 ]' "범위 밖 메뉴가 실패 거래로 로그에 남음"

run T05_nonnumeric_menu "$CARD_OK" '2345\n3\n2345\nabc\n' 15
check T05 '[ "$(count "잔액조회" log.utf8)" -le 1 ]' "숫자가 아닌 메뉴가 직전 거래(잔액조회)를 다시 실행하지 않음 (잔액조회 기록 $(count "잔액조회" log.utf8)건)"

run T06_eof_reuse "$CARD_OK" '2345\n3\n' 14
check T06 '[ "$(count "인증 중... 성공" out.txt)" -eq 1 ]' "입력이 끝난 뒤 이전 PIN으로 재인증되지 않음 (성공 $(count "인증 중... 성공" out.txt)회)"

run T07_long_pin "$CARD_OK" "$(printf 'A%.0s' $(seq 1 36))\\n2345\\n3\\n" 9
check T07 '[ "$(count "(2/3)" out.txt)" -eq 0 ] && [ "$(count "인증 중... 성공" out.txt)" -eq 1 ]' "긴 PIN 한 번은 실패 1회로만 계산"

run T08_long_target "$CARD_OK" "2345\\n4\\n$(printf 'A%.0s' $(seq 1 3000))\\n1000\\n" 9
check T08 '[ "$(cat "$CUR/exit.code")" = 124 ] && [ "$(field 123456 3)" = 100000 ]' "3000자 대상 계좌 입력에도 프로세스가 죽지 않음 (종료코드 $(cat "$CUR/exit.code"), 124=제한시간까지 동작)"

run T09_cash_stock "$CARD_OK" '2345\n1\n150000\n2345\n1\n150000\n' 16 '123456 UserB 1000000 1000000 0 2345'
check T09 '[ "$(field 123456 3)" = 850000 ] && [ "$(count "현금 부족" log.utf8)" -ge 1 ] && [ "$(count "출금 실패: ATM 현금 부족" out.txt)" -eq 1 ]' "ATM 재고 200000원에서 두 번째 150000원 출금은 현금 부족, 실패 결과가 거래 Task에 회신됨 (잔액 $(field 123456 3))"

run T10_failed_amount_logged "$CARD_OK" '2345\n1\n500000\n' 9
check T10 '[ "$(count "500000원" log.utf8)" -ge 1 ]' "실패한 거래도 요청 금액(500000원)이 로그에 남음"

run T11_self_transfer "$CARD_OK" '2345\n4\n123456\n1000\n' 9
check T11 '[ "$(count "상태.*성공" log.utf8)" -eq 0 ] && [ "$(count "상태.*실패" log.utf8)" -ge 1 ]' "자기 계좌 이체는 실패로 처리"

run T12_bad_expire "11111111 2026" '2345\n3\n' 9
check T12 '[ "$(count "인증 중... 성공" out.txt)" -eq 0 ]' "형식이 잘못된 유효기간 카드는 거절"

run T13_withdraw_ok "$CARD_OK" '2345\n1\n30000\n' 9
check T13 '[ "$(field 123456 3)" = 70000 ] && [ "$(field 123456 5)" = 30000 ] && [ "$(count "30000원 출금 완료. 현재 잔액: 70000원" out.txt)" -eq 1 ]' "정상 출금 30000원: 잔액 70000, 사용액 30000, 결과가 거래 Task에 회신됨"

run T14_transfer_ok "$CARD_OK" '2345\n4\n012345\n20000\n' 9
check T14 '[ "$(field 123456 3)" = 80000 ] && [ "$(field 012345 3)" = 70000 ]' "정상 이체 20000원: 80000 / 70000"

run T15_deposit_ok "$CARD_OK" '2345\n2\n12345\n' 9
check T15 '[ "$(field 123456 3)" = 112345 ]' "정상 입금 12345원: 잔액 112345"

run T16_daily_limit "$CARD_OK" '2345\n1\n100001\n' 9 '123456 UserB 500000 100000 0 2345'
check T16 '[ "$(field 123456 3)" = 500000 ] && [ "$(count "한도" log.utf8)" -ge 1 ]' "잔액이 충분해도 일일 한도 초과 출금은 거절"

run T17_blank_line "$CARD_OK" '2345\n2\n1\n' 9 '012345 UserA 50000 100000 0 1234

123456 UserB 100000 100000 0 2345
234567 UserC 150000 100000 0 3456'
check T17 '[ "$(grep -c . "$CUR/accounts.txt")" -eq 3 ] && [ "$(awk "\$1==\"012345\"" "$CUR/accounts.txt" | wc -l)" -eq 1 ]' "빈 줄이 가짜 계좌로 복제되지 않음 (저장 후 $(grep -c . "$CUR/accounts.txt")줄)"

run T18_wrong_pin "$CARD_OK" '1111\n2222\n3333\n' 9
check T18 '[ "$(count "3회 실패" out.txt)" -eq 1 ] && [ "$(count "인증 중... 성공" out.txt)" -eq 0 ]' "PIN 3회 오류 시 카드 반환"

run T20_deposit_overflow "$CARD_OK" '2345\n2\n1000\n' 9 '123456 UserB 2147483000 100000 0 2345'
check T20 '[ "$(field 123456 3)" = 2147483000 ]' "32비트 잔액 범위를 넘는 입금은 거절 (현재 $(field 123456 3))"

run T21_transfer_overflow "$CARD_OK" '2345\n4\n012345\n1000\n' 9 '012345 UserA 2147483000 100000 0 1234
123456 UserB 100000 100000 0 2345'
check T21 '[ "$(field 012345 3)" = 2147483000 ] && [ "$(field 123456 3)" = 100000 ]' "받는 계좌 잔액 범위를 넘는 이체는 거절"

# AccountMutex 우선순위 상속: LOW(10)가 쥔 Mutex를 HIGH(1)가 기다리면 LOW가 PIP(0)로 올라갔다가 반환 후 10으로 복귀
mkdir -p "$WORK/pip"
cp "$ROOT/tests/mutex_pip_check.c" "$SRC"/*.h "$SRC"/*.H "$WORK/pip/" 2>/dev/null
cat > "$WORK/pip_build.bat" <<EOF
@echo off
call "$VSDEVCMD" -arch=x86 >nul
cd /d "%~1"
cl -nologo /MD /Ic:\\software\\ucos-II\\source /Ic:\\software\\ucos-II\\ports\\80x86\\win32\\vc\\src /I. mutex_pip_check.c c:\\software\\ucos-II\\source\\ucos_ii.c c:\\software\\ucos-II\\ports\\80x86\\win32\\vc\\src\\pc.c c:\\software\\ucos-II\\ports\\80x86\\win32\\vc\\src\\os_cpu_c.c winmm.lib user32.lib
EOF
cmd //c "$(cygpath -w "$WORK/pip_build.bat")" "$(cygpath -w "$WORK/pip")" > "$WORK/pip/build.log" 2>&1
CUR="$WORK/pip"
( cd "$CUR" && timeout 15 ./mutex_pip_check.exe > out.txt 2>&1 )
check T23 'grep -q "LOW_PRIO_BEFORE=10" "$CUR/out.txt" && grep -q "LOW_PRIO_WHILE_HIGH_WAITS=0" "$CUR/out.txt" && grep -q "LOW_PRIO_AFTER=10" "$CUR/out.txt"' "AccountMutex 우선순위 상속: 대기 중 LOW 10 → 0, 반환 후 10"

if [ "$SLOW" = 1 ]; then
    run T19_daily_reset "$CARD_OK" '' 70 '123456 UserB 100000 100000 40000 2345'
    check T19 '[ "$(field 123456 5)" = 0 ]' "1분 뒤 ResetTask가 일일 사용액을 0으로 초기화"

    # 거래 블록(16개)보다 많은 17건을 연속 처리해 메모리 파티션 블록이 반환되는지 확인
    run T22_mem_recycle "$CARD_OK" "$(printf '2345\\n3\\n%.0s' $(seq 1 17))" 110
    check T22 '[ "$(count "상태.*성공" log.utf8)" -eq 17 ] && [ "$(count "블록 부족" out.txt)" -eq 0 ]' "17건 연속 거래에도 메모리 블록 부족 없음 (성공 $(count "상태.*성공" log.utf8)건)"
fi

echo
echo "결과: 통과 $PASS, 실패 $FAIL"
[ "$FAIL" -gt 0 ] && echo "실패한 시나리오:$FAILED_NAMES"
[ "$FAIL" -eq 0 ]
