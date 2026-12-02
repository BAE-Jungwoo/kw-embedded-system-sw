# 광운대학교 임베디드시스템SW설계 (Embedded System SW Design)

광운대학교 컴퓨터정보공학부 **임베디드시스템SW설계** 강의 자료. RTOS(µC/OS-II) 기반 임베디드 시스템 설계 학습 및 ATM 시뮬레이터를 텀 프로젝트로 구현.

- 학번: 2019202084

## 자료

### Assignment 1 & 2
- `[Assignment1&2]2019202084_배정우.pdf` — 초기 과제 보고서

### 텀 프로젝트 — ATM Machine 시뮬레이터
- `[PROPOSAL]2019202084_배정우.pdf` — 프로젝트 제안서
- `[FINAL]2019202084_배정우/` — 최종 산출물
  - `ATM.h`, `ATM_machine.c`: ATM 본체 (계좌 관리, 잔액, 출금 한도, PIN 검증)
  - `INCLUDES.H`, `app_cfg.h`: µC/OS-II 헤더 모음, 응용 설정 헤더
  - `accounts.txt`, `cards.txt`, `card_map.txt`: 계좌/카드 데이터 파일
  - `makefile`: 빌드 스크립트 (nmake)
  - `[FINAL]2019202084_배정우.pdf`: 최종 보고서
- `tests/run_scenarios.sh`: 시나리오 테스트 스크립트

## Task 구성

```
CardReaderTask(6) ──CardToAuthQ──▶ AuthTask(5) ──AuthToTransQ──▶ TransactionTask(4) ──LogQ──▶ LogTask(10)
                                                                   출금 요청 │   ▲ 결과 회신
                                                                TransToCashQ │   │ CashResultMbox
                                                                             ▼   │
                                                                  CashDispenserTask(3)
ResetTask(1): 1분마다 일일 사용액 초기화 (커널에 추가한 OSResetDailyLimits 호출)
```

- `AccountMutex`: 계좌 배열 보호. 우선순위 상속(PIP = 0)이 있는 Mutex라, 낮은 Task가 쥐고 있는 동안 높은 Task가 기다리면 소유 Task를 PIP로 올려 우선순위 역전을 막음
- `CashBoxSem`: ATM 현금 재고 보호 (잠금 순서: CashBoxSem → AccountMutex)
- 출금: 거래 Task가 요청을 큐로 보내고 메일박스(`OSMboxPend`)로 결과를 기다림. 현금 Task가 우선순위가 높아 요청 즉시 처리 후 `OSMboxPost`로 회신
- 메시지 메모리: `malloc` 대신 µC/OS-II 메모리 파티션(`OSMemCreate`/`OSMemGet`/`OSMemPut`) 사용. 블록 수는 큐 크기 + 메시지를 들고 있을 수 있는 Task 수
- 괄호 안 숫자는 Task 우선순위

## 빌드와 실행

환경: Windows + Visual Studio 2022(x86 Developer Command Prompt) + `C:\SOFTWARE\uCOS-II` (µC/OS-II v2.52, Win32 포트)

```bat
cd "[FINAL]2019202084_배정우"
nmake
ATM_machine.exe
```

과제 요구사항에 따라 커널 `OS_CORE.C`에 아래 함수를 추가하고 `uCOS_II.H`에 원형을 선언해야 한다.
(과제 당시 작성한 원본이 남아 있지 않아 2026-11에 같은 동작으로 다시 작성, 2026-12 Mutex로 변경)

```c
#include "ATM.h"
void  OSResetDailyLimits (void)
{
    INT8U  err;
    int    i;
    OSMutexPend(AccountMutex, 0, &err);
    for (i = 0; i < account_count; i++) {
        accounts[i].daily_used = 0;
    }
    OSMutexPost(AccountMutex);
}
```

실행하면 같은 폴더의 `accounts.txt`가 거래 결과로 갱신되고 `log.txt`가 생성된다.

## 테스트

```bash
bash tests/run_scenarios.sh          # 21개 시나리오 (약 3분)
bash tests/run_scenarios.sh --slow   # 일일 초기화, 메모리 블록 반환 시나리오 포함 23개 (약 6분)
```

Git Bash에서 실행한다. 임시 폴더에 빌드하고 시나리오마다 계좌/카드 파일을 새로 만들어 표준 입력을 넣은 뒤, 저장된 잔액과 `log.txt`를 검사한다.

| 구분 | 원본 코드 | 개선 후 |
|---|---|---|
| T01~T18 | 통과 3 / 실패 15 | 통과 18 / 실패 0 |
| T19 (일일 초기화, `--slow`) | - | 통과 |
| T20~T21 (잔액 오버플로, 리뷰 후 추가) | - | 통과 |
| T22 (17건 연속 거래로 메모리 블록 반환 확인, `--slow`) | - | 통과 |
| T23 (`tests/mutex_pip_check.c`: Mutex 대기 중 LOW 우선순위 10 → 0 → 10) | - | 통과 |

## 개선 내역 (2026-12)

| 분류 | 문제 | 수정 |
|---|---|---|
| 입력 | 음수 출금으로 잔액이 늘어남, 문자 입금액이 쓰레기 값으로 입금 | `ReadAmount`: 1원 ~ 1천만 원만 허용 |
| 입력 | 입력이 끝나면 이전 PIN/메뉴를 재사용해 인증·거래 반복 | `ReadLine`이 EOF를 구분, 인증 중단 |
| 입력 | 긴 이체 계좌 입력(3000자)에서 버퍼 넘침으로 프로세스 종료 | 16바이트 버퍼 + 6자리 검사, 남은 입력 버림 |
| 동기화 | ATM 현금 재고가 출금마다 200000원으로 다시 채워짐 | 전역 `cash_stock`, `CashBoxSem`으로 보호 |
| 동기화 | 잔액 확인과 차감 사이에 다른 거래가 끼어들 수 있음 | 차감 직전 잠금 안에서 잔액/한도 재확인 |
| 동기화 | 파일 저장이 잠금 밖에서 실행 | 저장을 계좌 잠금 안으로 이동 |
| 로그 | 실패 거래의 금액이 0원, 실패해도 "완료" 출력 | 요청 금액 유지, 상태별 안내 문구 |
| 로그 | 범위 밖 메뉴가 "이체"로 기록 | enum + 이름 함수, "알 수 없음" |
| 업무 규칙 | 본인 계좌로 이체 가능 | 실패 처리 |
| 업무 규칙 | 입금/이체로 잔액이 32비트 long 범위를 넘을 수 있음 | 범위 초과 시 거절 |
| 파일 | `accounts.txt` 빈 줄이 직전 계좌로 복제 저장 | `sscanf` 길이 제한·반환값 검사 |
| 파일 | 유효기간 형식(YYYYMM) 미검사 | 6자리·월 1~12 검사, 위반 시 만료 처리 |
| 구조 | 계좌 검색 반복문 4곳 중복, 할당/큐 실패 미처리 | `FindAccountIndex`, `PostMsg`, NULL 검사 |
| RTOS | `malloc`/`free`는 할당 시간이 일정하지 않고 단편화 가능 | 메모리 파티션으로 교체 (블록 5/5/16개) |
| RTOS | 계좌 보호에 일반 세마포어 사용 (우선순위 상속 없음) | 우선순위 상속 Mutex(`OSMutexCreate`, PIP 0)로 교체 |
| RTOS | 출금 요청만 보내고 결과를 기다리지 않아 사용자에게 결과 안내 불가 | 메일박스로 결과 회신, 성공 시 남은 잔액 안내 |

## 알려진 한계

- 이체는 일일 출금 한도에 포함하지 않는다 (정책 결정 사항으로 남겨 둠).
- 과제 커널 설정이 `OS_TICKS_PER_SEC = 1`이라 1초 미만 지연(`OSTimeDlyHMSM(0,0,0,300)`)은 실제로 대기하지 않는다.
- 입력 대기(`fgets`)가 Windows 스레드를 막는 동안 낮은 우선순위 Task가 밀릴 수 있다 (Win32 포트 구조상 한계).
