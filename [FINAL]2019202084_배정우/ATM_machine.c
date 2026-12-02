#include "includes.h"
#include "ATM.h"
#include <errno.h>
#include <limits.h>

#define TASK_STK_SIZE 512
#define TIMESTAMP_SIZE 20   // "YYYY-MM-DD HH:MM" + 여유
#define MAX_TRANSACTION_AMOUNT 10000000L   // 1회 거래 금액 상한 (32비트 long 오버플로 방지)

// 각 task가 사용할 Stack 공간 정의 
OS_STK CardTaskStk[TASK_STK_SIZE];
OS_STK AuthTaskStk[TASK_STK_SIZE];
OS_STK TransTaskStk[TASK_STK_SIZE];
OS_STK CashTaskStk[TASK_STK_SIZE];
OS_STK LogTaskStk[TASK_STK_SIZE];
OS_STK ResetTaskStk[TASK_STK_SIZE];

// task 간 통신을 위한 메시지 큐
OS_EVENT *CardToAuthQ;
OS_EVENT *AuthToTransQ;
OS_EVENT *TransToCashQ;
OS_EVENT *LogQ;
OS_EVENT *CashResultMbox;   // 현금 Task -> 거래 Task 출금 결과 회신용 메일박스

// 공유 자원 보호
// AccountMutex: 계좌 배열 보호. 우선순위 상속(PIP)이 있는 Mutex를 사용해
//   낮은 Task가 잡고 있는 동안 높은 Task가 기다리면 소유 Task를 PIP로 올려 우선순위 역전을 막음
// CashBoxSem: ATM 현금 재고 보호 (잠금 순서: CashBoxSem → AccountMutex)
#define ACCOUNT_MUTEX_PIP 0   // 계좌를 쓰는 Task 중 가장 높은 ResetTask(1)보다 높고 비어 있는 우선순위
OS_EVENT *AccountMutex;
OS_EVENT *CashBoxSem;

static long cash_stock = 200000;  // ATM 내부의 현금량 (CashBoxSem으로 보호, 출금할 때마다 줄어듦)

// 거래 종류 (메뉴 번호 - 1)
typedef enum {
    TRANS_WITHDRAW = 0,     // 출금
    TRANS_DEPOSIT,          // 입금
    TRANS_BALANCE,          // 잔액조회
    TRANS_TRANSFER          // 이체
} TransType;

// 거래 상태
typedef enum {
    TX_PENDING = 0,     // 진행중
    TX_SUCCESS,         // 성공
    TX_FAILED           // 실패
} TransStatus;

// 구조체 정의
typedef struct {
    char card_number[9];        // 카드 번호
    int is_valid;               // 카드 유효성 (0: 만료, 1: 유효)
    char expire_date[7];        // 카드 유효 날짜
} CardInfo;


typedef struct {
    char account_number[7];     // 계좌 번호
    int transaction_type;       // 거래 종류 (TransType)
    long amount;                // 거래 금액
    char transaction_time[TIMESTAMP_SIZE];  // 거래 시간
    int status;                 // 상태 (TransStatus)
    char error_msg[50];         // 에러 메시지
} TransactionInfo;


typedef struct {
    char account_number[7];     // 인증된 계좌 번호
    int auth_ok;                // 인증 성공 여부
} AuthResult;


// 메시지용 고정 크기 메모리 파티션 (malloc 대신 사용: 할당 시간이 일정하고 단편화가 없음)
// 블록 수 = 큐 크기 + 메시지를 들고 있을 수 있는 Task 수
#define CARD_BLOCKS  5      // CardToAuthQ 3 + CardReaderTask 1 + AuthTask 1
#define AUTH_BLOCKS  5      // AuthToTransQ 3 + AuthTask 1 + TransactionTask 1
#define TRANS_BLOCKS 16     // LogQ 10 + TransToCashQ 3 + TransactionTask/CashDispenserTask/LogTask 각 1
static CardInfo        CardBlocks[CARD_BLOCKS];
static AuthResult      AuthBlocks[AUTH_BLOCKS];
static TransactionInfo TransBlocks[TRANS_BLOCKS];
OS_MEM *CardMem;
OS_MEM *AuthMem;
OS_MEM *TransMem;

// 계좌 데이터
AccountInfo accounts[MAX_ACCOUNTS];
int account_count = 0;

// 계좌 데이터 파일 로드 함수
void LoadAccountsFromFile(const char* filename) {
    FILE *fp = fopen(filename, "r");
    if (!fp) {
        printf("[시스템] 계좌 파일을 열 수 없습니다.\n");
        return;
    }

    char line[128];
    int line_no = 0;
    while (account_count < MAX_ACCOUNTS && fgets(line, sizeof(line), fp)) {
        AccountInfo acc;
        line_no++;
        // 필드 길이를 버퍼 크기에 맞춰 제한하고, 6개 항목이 모두 읽힌 줄만 계좌로 등록
        int fields = sscanf(line, "%6s %9s %ld %d %d %4s",
               acc.account_number,
               acc.owner_name,
               &acc.balance,
               &acc.daily_withdraw_limit,
               &acc.daily_used,
               acc.pin
            );
        if (fields != 6) {
            if (strspn(line, " \t\r\n") != strlen(line))
                printf("[시스템] accounts.txt %d번째 줄 형식 오류 → 건너뜀\n", line_no);
            continue;
        }
        accounts[account_count++] = acc;
    }
    fclose(fp);
    printf("[시스템] %d개의 계좌를 불러왔습니다.\n", account_count);
}


// 계좌 번호로 accounts 배열의 인덱스를 찾는 함수 (없으면 -1)
int FindAccountIndex(const char *account_number) {
    for (int i = 0; i < account_count; i++) {
        if (strcmp(accounts[i].account_number, account_number) == 0)
            return i;
    }
    return -1;
}


// 큐에 메시지를 보내는 함수: 큐가 가득 차 실패하면 메시지 블록을 파티션에 반환
int PostMsg(OS_EVENT *queue, OS_MEM *mem, void *msg) {
    if (OSQPost(queue, msg) != OS_NO_ERR) {
        printf("[시스템] 메시지 큐가 가득 차 요청을 처리하지 못했습니다.\n");
        OSMemPut(mem, msg);
        return 0;
    }
    return 1;
}


// 카드-계좌 매핑 함수
int FindAccountByCard(CardInfo *card) {
    FILE *fp = fopen("card_map.txt", "r");
    if (!fp) {
        printf("[시스템] 카드 매핑 파일을 열 수 없습니다.\n");
        return -1;
    }
    char line[64], card_no[9], acc_no[7];
    while (fgets(line, sizeof(line), fp)) {
        if (sscanf(line, "%8s %6s", card_no, acc_no) != 2) continue; // 빈 줄/형식 오류 건너뜀
        if (strcmp(card->card_number, card_no) == 0) {
            fclose(fp);
            return FindAccountIndex(acc_no);
        }
    }
    fclose(fp);
    return -1;
}


// 카드 유효성 검사 함수 (YYYYMM 6자리가 아니거나 월이 1~12가 아니면 만료로 처리)
int IsCardExpired(const char *expire_date) {
    int year, month;
    if (strlen(expire_date) != 6 || strspn(expire_date, "0123456789") != 6) return 1;
    sscanf(expire_date, "%4d%2d", &year, &month);
    if (month < 1 || month > 12) return 1;

    time_t now = time(NULL);
    struct tm *t = localtime(&now);

    int curr_year = t->tm_year + 1900;
    int curr_month = t->tm_mon + 1;

    if (year < curr_year) return 1;
    if (year == curr_year && month < curr_month) return 1;
    return 0;
}


// 거래 종류를 로그용 문자열로 바꾸는 함수
const char *TransTypeName(int type) {
    switch (type) {
    case TRANS_WITHDRAW: return "출금";
    case TRANS_DEPOSIT:  return "입금";
    case TRANS_BALANCE:  return "잔액조회";
    case TRANS_TRANSFER: return "이체";
    default:             return "알 수 없음";
    }
}


// 거래 상태를 로그용 문자열로 바꾸는 함수
const char *TransStatusName(int status) {
    switch (status) {
    case TX_PENDING: return "진행중";
    case TX_SUCCESS: return "성공";
    case TX_FAILED:  return "실패";
    default:             return "알 수 없음";
    }
}


// 현재 시간을 문자열로 반환하는 함수
void GetTimestamp(char *buf) {
    time_t now = time(NULL);
    struct tm *t = localtime(&now);
    strftime(buf, TIMESTAMP_SIZE, "%Y-%m-%d %H:%M", t);
}


// 표준 입력에서 한 줄을 읽고 개행을 지우는 함수
// 반환값: 1 정상, 0 입력 끝(EOF), -1 버퍼보다 긴 입력 (남은 글자는 버려서 다음 입력에 섞이지 않게 함)
int ReadLine(char *buf, int size) {
    if (fgets(buf, size, stdin) == NULL) {
        buf[0] = '\0';
        return 0;
    }

    size_t len = strcspn(buf, "\r\n");
    if (buf[len] == '\0' && !feof(stdin)) {
        int c;
        while ((c = getchar()) != '\n' && c != EOF);
        buf[0] = '\0';
        return -1;
    }
    buf[len] = '\0';
    return 1;
}


// 한 줄을 읽어 정수로 바꾸는 함수
// 반환값: 1 정상, 0 입력 끝(EOF), -1 숫자가 아니거나 범위를 벗어난 입력
int ReadLong(long *value) {
    char buf[32];
    char *end;
    int result = ReadLine(buf, sizeof(buf));
    if (result <= 0) return result;

    errno = 0;
    long parsed = strtol(buf, &end, 10);
    if (end == buf || *end != '\0' || errno == ERANGE) return -1;

    *value = parsed;
    return 1;
}


// 거래 금액을 입력받는 함수: 1원 이상 MAX_TRANSACTION_AMOUNT 이하만 허용
int ReadAmount(long *amount) {
    long value;
    int result = ReadLong(&value);
    if (result <= 0) return result;
    if (value <= 0 || value > MAX_TRANSACTION_AMOUNT) return -1;

    *amount = value;
    return 1;
}


// 계좌 데이터를 파일로 저장하는 함수
void SaveAccountsToFile(const char* filename) {
    FILE *fp = fopen(filename, "w");
    if (!fp) {
        printf("[시스템] 계좌 파일 저장 실패!\n");
        return;
    }

    for (int i = 0; i < account_count; i++) {
        fprintf(fp, "%s %s %ld %d %d %s\n",
                accounts[i].account_number,
                accounts[i].owner_name,
                accounts[i].balance,
                accounts[i].daily_withdraw_limit,
                accounts[i].daily_used,
                accounts[i].pin);
    }

    fclose(fp);
}


// 거래를 실패 상태로 표시하는 함수 (요청 금액은 그대로 두어 로그에 남김)
void MarkFailed(TransactionInfo *trans, const char* account_number, const char* err_msg) {
    if (trans->account_number != account_number)   // 같은 버퍼끼리 strcpy 하지 않도록
        strcpy(trans->account_number, account_number);
    strcpy(trans->error_msg, err_msg);
    trans->status = TX_FAILED;
    GetTimestamp(trans->transaction_time);
}


// 거래 실패 메시지를 로그 큐에 추가하는 함수
void PostFailedTrans(TransactionInfo *trans, const char* account_number, const char* err_msg) {
    MarkFailed(trans, account_number, err_msg);
    PostMsg(LogQ, TransMem, trans); // LogTask로 전송
}


// 카드 인식 Task
// cards.txt에서 카드 정보를 무작위로 선택하여 ATM에 삽입된 것처럼 처리
// 유효기간이 지난 카드는 거절하고, 유효한 카드는 다음 인증 Task로 전송
void CardReaderTask(void *pdata) {
    srand((unsigned)time(NULL)); // 랜덤 카드 선택용 시드 (rand 상태는 스레드마다 따로라 이 Task에서 한 번만 설정)
    while (1) {
        INT8U mem_err;
        CardInfo *card = (CardInfo*)OSMemGet(CardMem, &mem_err); // 카드 정보 블록 할당
        if (card == NULL) {
            printf("[시스템] 카드 메모리 블록 부족\n");
            OSTimeDlyHMSM(0,0,3,0);
            continue;
        }
        printf("\n=== ATM 기계 시뮬레이션 ===\n");

        // 카드 정보 자동 설정
        FILE *fp = fopen("cards.txt", "r");
        if (!fp) {
            printf("[시스템] 카드 정보 파일을 열 수 없습니다.\n");
            OSMemPut(CardMem, card); // 메모리 해제
            OSTimeDlyHMSM(0,0,3,0); // 3초 대기
            continue;
        }

        // cards.txt의 각 줄을 읽어서 배열에 저장
        char lines[10][20]; // 최대 10개의 카드 정보 저장
        int line_cnt = 0;
        while (line_cnt < 10 && fgets(lines[line_cnt], sizeof(lines[0]), fp)) {
            if (strspn(lines[line_cnt], " \t\r\n") == strlen(lines[line_cnt])) continue; // 빈 줄 건너뜀
            line_cnt++;     // 카드 정보 개수 카운트
        }
        fclose(fp);

        if (line_cnt == 0) {
            printf("[시스템] 카드 정보가 없습니다.\n");
            OSMemPut(CardMem, card); // 메모리 해제
            OSTimeDlyHMSM(0,0,3,0); // 3초 대기
            continue;
        }

        int random = rand() % line_cnt;
        // 랜덤으로 선택된 카드 정보를 구조체에 저장 (버퍼 크기에 맞춰 길이 제한)
        if (sscanf(lines[random], "%8s %6s", card->card_number, card->expire_date) != 2) {
            printf("[카드인식] 카드 정보 형식 오류 → 카드 반환\n");
            OSMemPut(CardMem, card);
            OSTimeDlyHMSM(0,0,3,0);
            continue;
        }

        printf("[카드인식] 카드가 삽입되었습니다. (카드 번호: %s)\n", card->card_number);
        OSTimeDlyHMSM(0,0,0,300); // 300ms 대기

        card->is_valid = !IsCardExpired(card->expire_date); // 카드 유효성 검사

        if (!card->is_valid) {
            printf("[카드인식] 카드 유효기간 만료 → 카드 반환\n");
            OSMemPut(CardMem, card); // 메모리 해제
            OSTimeDlyHMSM(0,0,3,0); // 3초 대기
            continue;
        }

        printf("[카드인식] 카드 정보 읽는 중... 완료\n");
        PostMsg(CardToAuthQ, CardMem, card); // 인증 Task로 전송
        OSTimeDlyHMSM(0,0,5,0); // 5초 대기
    }
}

// 인증 Task
// 카드 정보를 받고 계좌 정보를 확인하여 인증을 수행 
// 인증 성공 시, AuthResult를 TransactionTask로 전송
void AuthTask(void *pdata) {
    void *msg;
    INT8U err;
    while (1) {
        msg = OSQPend(CardToAuthQ, 0, &err); // CardToAuthQ에서 카드 메시지 수신
        CardInfo *card = (CardInfo*)msg;

        // 카드 정보를 이용하여 계좌 인덱스 찾기
        int acc_index = FindAccountByCard(card); 
        if (acc_index < 0) {
            printf("[PIN인증] 계좌를 찾을 수 없습니다 → 카드 반환\n");
            OSMemPut(CardMem, card); // 메모리 해제
            continue;
        }

        int attempt = 0;
        int auth_success = 0;
        char pin_input[20];

        while (attempt < 3) {
            printf("[PIN인증] PIN 번호 4자리를 입력하세요: ");
            if (ReadLine(pin_input, sizeof(pin_input)) == 0) break; // 입력 끝: 이전 입력을 재사용하지 않고 인증 중단

            // 입력된 PIN이 4자리가 아니면 실패
            if (strlen(pin_input) != 4) {
                printf("[PIN인증] 비밀번호 오류! (%d/3)\n", attempt + 1);
                attempt++;
                continue;
            }

            // 입력된 PIN이 숫자가 아니면 실패
            int is_digit = 1;
            for (int i = 0; i < 4; i++) {
                if (!isdigit((unsigned char)pin_input[i])) {
                    is_digit = 0;
                    break;
                }
            }
            if (!is_digit) {
                printf("[PIN인증] 비밀번호 오류! (%d/3)\n", attempt + 1);
                attempt++;
                continue;
            }

            // 입력된 PIN이 계좌의 PIN과 일치하면 인증 성공
            if (strncmp(pin_input, accounts[acc_index].pin, 4) == 0 && strlen(accounts[acc_index].pin) == 4) {
                auth_success = 1;
                break;
            } else {
                printf("[PIN인증] 비밀번호 오류! (%d/3)\n", attempt + 1);
                attempt++;
            }
        }

        // 3회 실패 시 카드 반환
        if (!auth_success) {
            if (attempt < 3) printf("\n[PIN인증] 입력이 없어 카드 반환\n");
            else printf("[PIN인증] 3회 실패 → 카드 반환\n");
            OSMemPut(CardMem, card);
            continue;
        }

        printf("[PIN인증] 인증 중... 성공\n");

        // 인증 결과를 AuthResult 구조체에 저장 후, TransactionTask로 전송
        AuthResult *result = (AuthResult*)OSMemGet(AuthMem, &err);
        if (result == NULL) {
            printf("[시스템] 인증 메모리 블록 부족 → 카드 반환\n");
            OSMemPut(CardMem, card);
            continue;
        }
        strcpy(result->account_number, accounts[acc_index].account_number);
        result->auth_ok = 1;

        PostMsg(AuthToTransQ, AuthMem, result);  // 인증 성공 결과를 TransactionTask로 전송
        OSMemPut(CardMem, card); // 카드 정보 메모리 해제
    }
}

// 거래 처리 Task
// 인증 Task로부터 받은 계좌에 대해 출금, 입금, 잔액조회, 이체를 처리
// 출금 요청은 CashDispenserTask로 전달
// 입금/잔액조회/이체 요청은 직접 처리하고 LogTask로 결과 전달
void TransactionTask(void *pdata) {
    void *msg;
    INT8U err;
    while (1) {
        // 인증 Task로부터 인증 결과 수신
        msg = OSQPend(AuthToTransQ, 0, &err);
        AuthResult *auth = (AuthResult*)msg;

        // 사용자에게 거래 선택 요청
        printf("[거래처리] 거래 메뉴를 선택하세요\n");
        printf("           1. 출금  2. 입금  3. 잔액조회  4. 이체\n");
        long choice = 0;
        printf("[거래처리] 선택: ");
        int menu_result = ReadLong(&choice);

        // 거래 정보 블록 할당 후 0으로 초기화
        TransactionInfo *trans = (TransactionInfo*)OSMemGet(TransMem, &err);
        if (trans != NULL) memset(trans, 0, sizeof(TransactionInfo));
        if (trans == NULL) {
            printf("[시스템] 거래 메모리 블록 부족 → 거래 취소\n");
            OSMemPut(AuthMem, auth);
            continue;
        }
        // 메뉴 번호가 1~4일 때만 거래 종류로 변환 (그 외는 -1 → 로그에 "알 수 없음")
        trans->transaction_type = (menu_result == 1 && choice >= 1 && choice <= 4) ? (int)choice - 1 : -1;
        trans->status = TX_PENDING;
        strcpy(trans->error_msg, ""); // 기본 에러 메시지
        strcpy(trans->account_number, auth->account_number);

        // 계좌 인덱스 탐색
        int acc_index = FindAccountIndex(auth->account_number);

        // 계좌를 찾을 수 없으면 거래 거절
        if (acc_index == -1) {
            printf("[거래처리] 계좌를 찾을 수 없습니다.\n");
            PostFailedTrans(trans, auth->account_number, "계좌를 찾을 수 없습니다.");
            OSMemPut(AuthMem, auth);
            continue;
        }

        // 메뉴 입력이 숫자가 아니거나 1~4 밖이면 거래 취소
        if (menu_result != 1 || choice < 1 || choice > 4) {
            printf("[거래처리] 잘못된 메뉴 선택 → 거래 취소\n");
            PostFailedTrans(trans, auth->account_number, "잘못된 메뉴 선택");
            OSMemPut(AuthMem, auth);
            continue;
        }

        // 출금 선택
        if (choice == 1) {
            printf("[거래처리] 출금을 선택하셨습니다.\n");
            printf("[거래처리] 출금액을 입력하세요: ");
            if (ReadAmount(&trans->amount) != 1) {
                printf("[거래처리] 잘못된 금액 → 거래 취소\n");
                PostFailedTrans(trans, auth->account_number, "잘못된 금액 입력");
                OSMemPut(AuthMem, auth);
                continue;
            }

            OSMutexPend(AccountMutex, 0, &err); // 계좌 정보 동기화
            // 잔액 부족
            if (trans->amount > accounts[acc_index].balance) {
                printf("[거래처리] 잔액 부족으로 거래 거절\n");
                PostFailedTrans(trans, auth->account_number, "잔액 부족");
                OSMutexPost(AccountMutex); // 계좌 정보 동기화
                OSMemPut(AuthMem, auth);
                continue;
            }
            // 일일 출금 한도 초과
            if (accounts[acc_index].daily_used + trans->amount > accounts[acc_index].daily_withdraw_limit) {
                printf("[거래처리] 일일 출금 한도 초과로 거래 거절\n");
                printf("[안내] 오늘 남은 출금 가능 금액은 %d원입니다.\n",
                    accounts[acc_index].daily_withdraw_limit - accounts[acc_index].daily_used);
                PostFailedTrans(trans, auth->account_number, "일일 출금 한도 초과");
                OSMutexPost(AccountMutex); // 계좌 정보 동기화
                OSMemPut(AuthMem, auth);
                continue;
            }
            OSMutexPost(AccountMutex); // 계좌 정보 동기화

            // 여기서 계좌 차감하지 않고 출금 Task로 넘긴 뒤, 메일박스로 처리 결과를 받음
            // (현금 Task가 우선순위가 높아 요청을 보내는 즉시 실행되고 결과를 회신)
            trans->status = TX_PENDING;
            if (PostMsg(TransToCashQ, TransMem, trans)) { // 출금 Task로 전달
                trans = (TransactionInfo*)OSMboxPend(CashResultMbox, 0, &err);

                if (trans->status == TX_SUCCESS) {
                    OSMutexPend(AccountMutex, 0, &err);
                    long balance_after = accounts[acc_index].balance;
                    OSMutexPost(AccountMutex);
                    printf("[거래처리] %ld원 출금 완료. 현재 잔액: %ld원\n", trans->amount, balance_after);
                } else {
                    printf("[거래처리] 출금 실패: %s\n", trans->error_msg);
                }
                PostMsg(LogQ, TransMem, trans); // LogTask로 전달
            }
        }

        // 입금 선택
        else if(choice == 2){                           
            printf("[거래처리] 입금을 선택하셨습니다.\n");
            printf("[거래처리] 입금액을 입력하세요: ");
            if (ReadAmount(&trans->amount) != 1) {
                printf("[거래처리] 잘못된 금액 → 거래 취소\n");
                PostFailedTrans(trans, auth->account_number, "잘못된 금액 입력");
                OSMemPut(AuthMem, auth);
                continue;
            }

            OSMutexPend(AccountMutex, 0, &err); // 계좌 정보 동기화 (변경과 파일 저장을 한 번에)
            if (accounts[acc_index].balance > LONG_MAX - trans->amount) {
                printf("[거래처리] 잔액 한도 초과로 입금 거절\n");
                PostFailedTrans(trans, auth->account_number, "잔액 한도 초과");
                OSMutexPost(AccountMutex);
                OSMemPut(AuthMem, auth);
                continue;
            }
            accounts[acc_index].balance += trans->amount;
            long balance_after = accounts[acc_index].balance;
            SaveAccountsToFile("accounts.txt");
            OSMutexPost(AccountMutex); // 계좌 정보 동기화

            trans->status = TX_SUCCESS;
            GetTimestamp(trans->transaction_time); // 거래 시간 저장

            printf("[거래처리] %ld원 입금 완료. 현재 잔액: %ld원\n",
                   trans->amount, balance_after);

            PostMsg(LogQ, TransMem, trans); // LogTask로 전달
        }

        // 잔액조회 선택
        else if(choice == 3){                           
            OSMutexPend(AccountMutex, 0, &err); // 계좌 정보 동기화
            printf("[거래처리] 잔액조회를 선택하셨습니다.\n");
            printf("[거래처리] 현재 잔액: %ld원\n", accounts[acc_index].balance);
            OSMutexPost(AccountMutex); // 계좌 정보 동기화

            trans->amount = 0; // 금액 없음
            trans->status = TX_SUCCESS;
            GetTimestamp(trans->transaction_time); // 거래 시간 저장

            PostMsg(LogQ, TransMem, trans); // LogTask로 전달
        }

        // 이체 선택            
        else if(choice == 4){                           
            printf("[거래처리] 이체를 선택하셨습니다.\n");
            char target_account[16];
            printf("[거래처리] 이체 대상 계좌번호 입력: ");
            if (ReadLine(target_account, sizeof(target_account)) != 1 || strlen(target_account) != 6) {
                printf("[거래처리] 계좌번호는 6자리여야 합니다 → 거래 취소\n");
                PostFailedTrans(trans, auth->account_number, "잘못된 계좌번호 입력");
                OSMemPut(AuthMem, auth);
                continue;
            }
            printf("[거래처리] 이체액을 입력하세요: ");
            if (ReadAmount(&trans->amount) != 1) {
                printf("[거래처리] 잘못된 금액 → 거래 취소\n");
                PostFailedTrans(trans, auth->account_number, "잘못된 금액 입력");
                OSMemPut(AuthMem, auth);
                continue;
            }

            // 이체 대상 계좌 찾기
            int target_index = FindAccountIndex(target_account);

            if (target_index == -1) {
                printf("[거래처리] 이체 대상 계좌가 존재하지 않습니다.\n");
                PostFailedTrans(trans, auth->account_number, "이체 대상 계좌가 존재하지 않습니다.");
                OSMemPut(AuthMem, auth);
                continue;
            }

            // 자기 계좌로의 이체는 거절
            if (target_index == acc_index) {
                printf("[거래처리] 본인 계좌로는 이체할 수 없습니다.\n");
                PostFailedTrans(trans, auth->account_number, "본인 계좌로 이체 불가");
                OSMemPut(AuthMem, auth);
                continue;
            }

            OSMutexPend(AccountMutex, 0, &err); // 계좌 정보 동기화

            // 잔액 부족
            if (trans->amount > accounts[acc_index].balance) {
                printf("[거래처리] 잔액 부족으로 이체 실패\n");
                PostFailedTrans(trans, auth->account_number, "이체 잔액 부족");
                OSMutexPost(AccountMutex); // 계좌 정보 동기화
                OSMemPut(AuthMem, auth);
                continue;
            }

            // 받는 계좌 잔액이 long 범위를 넘으면 실패
            if (accounts[target_index].balance > LONG_MAX - trans->amount) {
                printf("[거래처리] 받는 계좌 잔액 한도 초과로 이체 실패\n");
                PostFailedTrans(trans, auth->account_number, "받는 계좌 잔액 한도 초과");
                OSMutexPost(AccountMutex);
                OSMemPut(AuthMem, auth);
                continue;
            }

            // 이체 처리
            accounts[acc_index].balance -= trans->amount; // 출금 계좌에 금액 차감
            accounts[target_index].balance += trans->amount; // 입금 계좌에 금액 추가
            long balance_after = accounts[acc_index].balance;
            SaveAccountsToFile("accounts.txt");
            OSMutexPost(AccountMutex); // 계좌 정보 동기화

            trans->status = TX_SUCCESS;
            GetTimestamp(trans->transaction_time); // 거래 시간 저장

            printf("[거래처리] %ld원 이체 완료. 현재 잔액: %ld원\n",
                   trans->amount, balance_after);

            PostMsg(LogQ, TransMem, trans); // LogTask로 전달
        }
        OSMemPut(AuthMem, auth); // 메모리 해제
    }
}

// 현금 출납 Task
// 출금 요청을 처리하고 ATM 내부의 현금량을 관리하며 계좌 금액을 차감
void CashDispenserTask(void *pdata) {
    void *msg;
    INT8U err;

    while (1) {
        // 거래 Task로부터 출금 요청 수신
        msg = OSQPend(TransToCashQ, 0, &err);
        TransactionInfo *trans = (TransactionInfo*)msg;

        // 출금일 때만 현금 출납 처리
        if (trans->transaction_type == TRANS_WITHDRAW) {
            // 계좌 인덱스 탐색
            int acc_index = FindAccountIndex(trans->account_number);

            // 현금 상자 → 계좌 순서로 잠그고, 차감 직전에 잔액/한도를 다시 확인
            // (거래 Task의 확인과 차감 사이에 다른 거래가 끼어들어도 잔액이 음수가 되지 않도록)
            const char *reject_msg = NULL;
            OSSemPend(CashBoxSem, 0, &err);
            OSMutexPend(AccountMutex, 0, &err);
            if (acc_index < 0) {
                reject_msg = "계좌를 찾을 수 없습니다.";
            } else if (trans->amount > cash_stock) {
                reject_msg = "ATM 현금 부족";
            } else if (trans->amount > accounts[acc_index].balance) {
                reject_msg = "잔액 부족";
            } else if (accounts[acc_index].daily_used + trans->amount > accounts[acc_index].daily_withdraw_limit) {
                reject_msg = "일일 출금 한도 초과";
            } else {
                cash_stock -= trans->amount;                       // ATM 내 현금 차감
                accounts[acc_index].balance -= trans->amount;      // 계좌에서 출금액 차감
                accounts[acc_index].daily_used += trans->amount;
                SaveAccountsToFile("accounts.txt");
            }
            OSMutexPost(AccountMutex);
            OSSemPost(CashBoxSem);

            if (reject_msg != NULL) {
                if (strcmp(reject_msg, "ATM 현금 부족") == 0) printf("[현금출납] 현금 부족! 관리자 호출 필요\n");
                else printf("[현금출납] %s → 출금 취소\n", reject_msg);
                MarkFailed(trans, trans->account_number, reject_msg);
            } else {
                printf("[현금출납] 현금 준비 중... %ld원 배출\n", trans->amount);
                trans->status = TX_SUCCESS;
                GetTimestamp(trans->transaction_time); // 거래 시간 저장
            }
        } else {
            MarkFailed(trans, trans->account_number, "출금이 아닌 요청");
        }

        // 처리 결과를 거래 Task에 회신 (로그 기록은 거래 Task가 담당)
        if (OSMboxPost(CashResultMbox, (void*)trans) != OS_NO_ERR) {
            printf("[현금출납] 결과 회신 실패\n");
            PostMsg(LogQ, TransMem, trans);
        }
    }
}

// 로그 관리 Task
// 모든 거래 결과를 log.txt에 기록
void LogTask(void *pdata) {
    void *msg;
    INT8U err;
    FILE *log_fp;

    while (1) {
        // LogQ로부터 거래 결과 수신
        msg = OSQPend(LogQ, 0, &err);
        TransactionInfo *trans = (TransactionInfo*)msg;

        log_fp = fopen("log.txt", "a");
        if (!log_fp) {
            printf("[로그관리] log.txt 파일을 열 수 없습니다.\n");
            OSMemPut(TransMem, trans);
            continue;
        }

        // 거래 내용 파일에 기록
        fprintf(log_fp, "[거래기록]\n");
        fprintf(log_fp, "계좌번호    : %s\n", trans->account_number);
        fprintf(log_fp, "거래종류    : %s\n",
                TransTypeName(trans->transaction_type));
        fprintf(log_fp, "거래금액    : %ld원\n", trans->amount);
        fprintf(log_fp, "거래시간    : %s\n", trans->transaction_time);
        fprintf(log_fp, "상태        : %s\n",
                TransStatusName(trans->status));
        if (trans->status == TX_FAILED) {
            fprintf(log_fp, "에러메시지  : %s\n", trans->error_msg);
        }
        fprintf(log_fp, "-----------------------------------\n");

        fclose(log_fp);

        if (trans->status == TX_SUCCESS) printf("[시스템] 거래가 완료되었습니다. 카드를 회수하세요.\n");
        else printf("[시스템] 거래가 취소되었습니다. 카드를 회수하세요.\n");

        OSMemPut(TransMem, trans); // 거래 정보 동적 할당 해제
        OSTimeDlyHMSM(0, 0, 0, 500);
    }
}

// 일일 사용액 초기화 Task
// 일정 시간(1분)마다 모든 계좌의 일일 사용액을 초기화하고 파일에 저장
void ResetTask(void *pdata) {
    INT8U err;
    while (1) {
        OSTimeDlyHMSM(0, 1, 0, 0);  // 시연을 위해 1분에 한 번씩 일일 사용액 초기화
        OSResetDailyLimits(); // 커널 함수 호출, daily_used 초기화 (내부에서 AccountMutex 사용)

        OSMutexPend(AccountMutex, 0, &err); // 저장 중 다른 Task가 계좌를 바꾸지 않도록
        SaveAccountsToFile("accounts.txt"); // 계좌 정보 파일 저장
        OSMutexPost(AccountMutex);
    }
}


// 메인 함수
int main(void) {
    OSInit();                               // uC/OS-II 커널 초기화
    LoadAccountsFromFile("accounts.txt");   // 계좌 정보 파일 로드

    // Mutex, 세마포어 생성
    INT8U err;
    AccountMutex = OSMutexCreate(ACCOUNT_MUTEX_PIP, &err);  // 계좌 정보 동기화 (우선순위 상속)
    CashBoxSem = OSSemCreate(1);              // 현금 상자 동기화

    // 메시지 큐 생성
    void *cardBuf[3], *authBuf[3], *transBuf[3], *logBuf[10];
    CardToAuthQ = OSQCreate(&cardBuf[0], 3);            // 카드 Task -> 인증 Task
    AuthToTransQ = OSQCreate(&authBuf[0], 3);           // 인증 Task -> 거래 Task
    TransToCashQ = OSQCreate(&transBuf[0], 3);          // 거래 Task -> 현금 Task
    LogQ = OSQCreate(&logBuf[0], 10);                   // 거래 Task -> 로그 Task
    CashResultMbox = OSMboxCreate((void*)0);            // 현금 Task -> 거래 Task (출금 결과)

    if (!AccountMutex || !CashBoxSem || !CardToAuthQ || !AuthToTransQ || !TransToCashQ || !LogQ || !CashResultMbox) {
        printf("[시스템] Mutex/세마포어/메시지 큐 생성 실패\n");
        return 1;
    }

    // 메시지용 메모리 파티션 생성
    CardMem  = OSMemCreate(CardBlocks,  CARD_BLOCKS,  sizeof(CardInfo),        &err);
    AuthMem  = OSMemCreate(AuthBlocks,  AUTH_BLOCKS,  sizeof(AuthResult),      &err);
    TransMem = OSMemCreate(TransBlocks, TRANS_BLOCKS, sizeof(TransactionInfo), &err);
    if (!CardMem || !AuthMem || !TransMem) {
        printf("[시스템] 메모리 파티션 생성 실패\n");
        return 1;
    }

    // 태스크 생성
    OSTaskCreate(CardReaderTask, 0, &CardTaskStk[TASK_STK_SIZE-1], 6);      // 카드 인식
    OSTaskCreate(AuthTask, 0, &AuthTaskStk[TASK_STK_SIZE-1], 5);            // 인증
    OSTaskCreate(TransactionTask, 0, &TransTaskStk[TASK_STK_SIZE-1], 4);    // 거래
    OSTaskCreate(CashDispenserTask, 0, &CashTaskStk[TASK_STK_SIZE-1], 3);   // 현금
    OSTaskCreate(LogTask, 0, &LogTaskStk[TASK_STK_SIZE-1], 10);             // 로그
    OSTaskCreate(ResetTask, 0, &ResetTaskStk[TASK_STK_SIZE-1], 1);         // 일일 사용액 초기화

    OSStart(); // 멀티태스킹 시작
    return 0;
}
