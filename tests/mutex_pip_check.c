/* AccountMutex 우선순위 상속(PIP) 확인 프로그램
 * LOW(10)가 Mutex를 쥔 상태에서 HIGH(1)가 기다리면 LOW의 우선순위가 PIP(0)로 올라가는지 출력한다.
 * 커널의 OSResetDailyLimits가 ATM.h를 참조하므로 계좌 관련 전역 변수를 함께 정의한다.
 */
#include "includes.h"
#include "ATM.h"

AccountInfo accounts[MAX_ACCOUNTS];
int account_count = 0;
OS_EVENT *AccountMutex;
OS_STK LowStk[512], HighStk[512];

// Mutex를 먼저 잡는 낮은 우선순위 Task
void LowTask(void *pdata) {
    INT8U err;
    OSMutexPend(AccountMutex, 0, &err);
    printf("LOW_PRIO_BEFORE=%d\n", OSTCBCur->OSTCBPrio);
    OSTimeDly(2);
    printf("LOW_PRIO_WHILE_HIGH_WAITS=%d\n", OSTCBCur->OSTCBPrio);
    OSMutexPost(AccountMutex);
    printf("LOW_PRIO_AFTER=%d\n", OSTCBCur->OSTCBPrio);
    fflush(stdout);
    exit(0);
}

// 나중에 같은 Mutex를 기다리는 높은 우선순위 Task
void HighTask(void *pdata) {
    INT8U err;
    OSTimeDly(1);
    OSMutexPend(AccountMutex, 0, &err);
    printf("HIGH_GOT_MUTEX\n");
    OSMutexPost(AccountMutex);
    for (;;) OSTimeDly(10);
}

int main(void) {
    INT8U err;
    OSInit();
    AccountMutex = OSMutexCreate(0, &err);
    OSTaskCreate(LowTask, 0, &LowStk[511], 10);
    OSTaskCreate(HighTask, 0, &HighStk[511], 1);
    OSStart();
    return 0;
}
