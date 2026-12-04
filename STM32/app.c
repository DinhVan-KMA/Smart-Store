/*
 * app.c - STM32F103 + HAL + FreeRTOS (CMSIS-RTOS v2)
 *
 *  4 task:
 *    IrTask     (High,         1 ms) : dem khach 2 mat than
 *    AlarmTask  (AboveNormal, 20 ms) : cam bien an ninh, bao dong, coi + den, doc the RFID o cong ra (moi 200 ms)
 *    CommTask   (Normal,      20 ms) : nhan lenh tu ESP32, gui STS moi 1 s
 *    SimTask    (Low)                : goi dien + nhan tin qua A7680C (chan vai giay nen de uu tien thap nhat)
 *
 *  Dem khach: IR_Process() chay moi 1 ms trong IrTask (vTaskDelayUntil)
 *
 *  Quy tac: CHI goi dien va nhan tin khi DONG CUA. Dang mo cua thi chi coi + den + bao ve ESP32/dashboard.
 */
#include "app.h"
#include "main.h"
#include "cmsis_os.h"
#include "FreeRTOS.h"
#include "task.h"
#include <string.h>
#include <stdio.h>
#include <stdlib.h>
#include "mfrc522.h"
#include "sim_a7680.h"

_Static_assert(configTICK_RATE_HZ >= 1000, "IrTask can configTICK_RATE_HZ >= 1000 (chu ky 1 ms)");

extern UART_HandleTypeDef huart1;   /* ESP32 */
extern UART_HandleTypeDef huart2;   /* SIM A7680C */

/* ======================= CAU HINH ======================= */
#define STORE_CLOSED_DEFAULT   0          /* 1 = khoi dong o trang thai DONG CUA (tien test bao dong) */
#define SMOKE_WARMUP_MS        60000UL    /* MQ-2 can lam nong, bo qua bao khoi luc moi bat */
#define SMOKE_CONFIRM_MS       3000UL     /* khoi phai lien tuc ngan nay ms moi bao */
#define INTRUSION_CONFIRM_MS   2000UL     /* dong cua + cua mo + chuyen dong lien tuc ngan nay ms moi bao */
#define ALERT_COOLDOWN_MS      120000UL   /* nghi giua 2 lan bao cung loai (2 phut) */

#define RFID_POLL_MS           200        /* chu ky doc RC522 o cong */
#define RFID_REPORT_MS         5000UL     /* cung mot the: chi bao lai sau ngan nay ms */
#define RFID_SIREN_MS          3000UL     /* coi + den keu them ngan nay ms sau lan doc the cuoi */

#define SIM_SMS_AND_CALL       1          /* tham so thu 2 cua Sim_Alert() */

/* Dem khach bang 2 mat than (lay mau moi 1 ms) */
#define IR_ACTIVE_LEVEL        GPIO_PIN_RESET  /* muc doc duoc khi tia BI CHAN */
#define IR_DEBOUNCE_MS         15U
#define IR_SEQ_TIMEOUT_MS      1500U
#define IR_CLEAR_HOLD_MS       50U
#define IR_COUNT_NEEDS_DOOR    1               /* 1: chi dem khi cua hang dang mo */

/* Chan GPIO */
#define SMOKE_PORT     GPIOA
#define SMOKE_PIN      GPIO_PIN_0     /* MQ-2: LOW = co khoi */
#define BUZZER_PORT    GPIOA
#define BUZZER_PIN     GPIO_PIN_1
#define ALARM_LED_PORT GPIOA
#define ALARM_LED_PIN  GPIO_PIN_4
#define PIR_PORT       GPIOA
#define PIR_PIN        GPIO_PIN_5     /* PIR: HIGH = co chuyen dong */
#define DOOR_PORT      GPIOA
#define DOOR_PIN       GPIO_PIN_6     /* MC-38: HIGH = cua mo */
#define IR1_PORT       GPIOA
#define IR1_PIN        GPIO_PIN_7
#define IR2_PORT       GPIOB
#define IR2_PIN        GPIO_PIN_0

/* ======================= BIEN DUNG CHUNG ======================= */
typedef struct {
    char    text[96];
    uint8_t call;
} SimMsg;

/* storeClosed = 1 nghia la DONG CUA */
static volatile uint8_t  storeClosed = STORE_CLOSED_DEFAULT;
static volatile uint8_t  smokeDetected = 0, doorOpened = 0, motionDetected = 0;

static char              rfidUidStr[20] = "None";   /* ghi/doc trong vung critical */
static volatile uint8_t  rfidActive = 0;
static volatile uint32_t rfidTimer = 0;
volatile uint8_t         rc522_ver = 0;             /* de xem trong cua so Watch khi debug */

/* Cac bien duoi day do IR_Process (IrTask) ghi */
static volatile int      customerCount = 0;
static volatile uint32_t totalIn = 0, totalOut = 0;
static volatile uint8_t  ir1Blocked = 0, ir2Blocked = 0;
static volatile uint8_t  irCountEnabled = 0;
static volatile uint32_t irTickCount = 0;

static osMutexId_t        espMutex = NULL;           /* bao ve UART1 vi nhieu task cung gui */
static osMessageQueueId_t simQueue = NULL;

/* ======================= UART1 <-> ESP32 ======================= */
#define RX_LINE_LEN  64
#define RX_Q_LEN     4

static volatile uint8_t uartRxByte;
static char             rxLine[RX_LINE_LEN];
static uint8_t          rxLen = 0;
static char             rxQ[RX_Q_LEN][RX_LINE_LEN];  /* hang doi dong lenh: ngat ghi, CommTask doc */
static volatile uint8_t rxHead = 0, rxTail = 0;

void HAL_UART_RxCpltCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART1) {
        char c = (char)uartRxByte;
        if (c == '\n' || c == '\r') {
            if (rxLen > 0) {
                uint8_t next = (uint8_t)((rxHead + 1U) % RX_Q_LEN);
                if (next != rxTail) {                /* con cho thi cat dong lenh */
                    rxLine[rxLen] = '\0';
                    memcpy(rxQ[rxHead], rxLine, (size_t)rxLen + 1U);
                    rxHead = next;
                }
            }
            rxLen = 0;
        } else if (rxLen < RX_LINE_LEN - 1) {
            rxLine[rxLen++] = c;
        } else {
            rxLen = 0;
        }
        HAL_UART_Receive_IT(&huart1, (uint8_t *)&uartRxByte, 1);
    }
}

/* Gap loi (vi du overrun) thi nghe lai, khong de UART bi treo */
void HAL_UART_ErrorCallback(UART_HandleTypeDef *huart)
{
    if (huart->Instance == USART1) {
        HAL_UART_Receive_IT(&huart1, (uint8_t *)&uartRxByte, 1);
    }
}

/* Gui khung "$<noi dung>*<checksum>\n", checksum = XOR cac ky tu trong <noi dung>, 2 ky tu hex */
static void Esp_SendFrame(const char *payload)
{
    static char frame[200];                          /* dung chung, duoc mutex bao ve */
    uint8_t locked = 0;
    uint8_t cs = 0;
    int n;

    if (espMutex != NULL && osKernelGetState() == osKernelRunning) {
        if (osMutexAcquire(espMutex, 300) != osOK) return;
        locked = 1;
    }
    for (const char *p = payload; *p != '\0'; p++) {
        cs ^= (uint8_t)*p;
    }
    n = snprintf(frame, sizeof(frame), "$%s*%02X\n", payload, cs);
    if (n > 0) {
        if (n >= (int)sizeof(frame)) n = (int)sizeof(frame) - 1;
        HAL_UART_Transmit(&huart1, (uint8_t *)frame, (uint16_t)n, 100);
    }
    if (locked) osMutexRelease(espMutex);
}

/* Giu nguyen ten Debug_Log: noi dung duoc gui di duoi dang "LOG,<noi dung>" (bo xuong dong) */
void Debug_Log(char *message)
{
    char payload[160];
    size_t n = 4;
    memcpy(payload, "LOG,", 4);
    for (const char *p = message; *p != '\0' && n < sizeof(payload) - 1; p++) {
        if (*p != '\r' && *p != '\n') {
            payload[n++] = *p;
        }
    }
    payload[n] = '\0';
    Esp_SendFrame(payload);
}

/* Xu ly mot dong lenh tu ESP32: CMD,NIGHT=1 (dong cua), CMD,NIGHT=0 (mo cua) */
static void Process_Esp_Line(const char *line)
{
    const char *p = strstr(line, "CMD,NIGHT=");
    if (p) {
        int v = atoi(p + 10);
        if (v == 0 || v == 1) storeClosed = (uint8_t)v;
        return;
    }
}

/* ======================= DEM KHACH (BAN NGAN 4 TRANG THAI) ======================= */
static void IR_Process(void)
{
    static uint8_t  c1 = 0, c2 = 0;       /* bo dem chong rung */
    static uint8_t  irState = 0;          /* 0: nghi, 1: IR1 truoc (di vao), 2: IR2 truoc (di ra), 3: cho thong tia */
    static uint16_t irTimer = 0;

    uint8_t raw1 = (HAL_GPIO_ReadPin(IR1_PORT, IR1_PIN) == IR_ACTIVE_LEVEL) ? 1U : 0U;
    uint8_t raw2 = (HAL_GPIO_ReadPin(IR2_PORT, IR2_PIN) == IR_ACTIVE_LEVEL) ? 1U : 0U;

    irTickCount++;

    /* Loc nhieu: chi doi trang thai khi gia tri moi giu lien tuc IR_DEBOUNCE_MS */
    if (raw1 != ir1Blocked) { if (++c1 >= IR_DEBOUNCE_MS) { ir1Blocked = raw1; c1 = 0; } } else { c1 = 0; }
    if (raw2 != ir2Blocked) { if (++c2 >= IR_DEBOUNCE_MS) { ir2Blocked = raw2; c2 = 0; } } else { c2 = 0; }

    if (!irCountEnabled) {                /* dang tat dem (dong cua) */
        irState = 0;
        irTimer = 0;
        return;
    }

    switch (irState) {
        case 0:
            if (ir1Blocked && !ir2Blocked)      { irState = 1; irTimer = 0; }
            else if (ir2Blocked && !ir1Blocked) { irState = 2; irTimer = 0; }
            break;

        case 1:                           /* IR1 truoc, cho IR2 => di VAO */
            if (ir2Blocked) {
                customerCount++;
                totalIn++;
                irState = 3;
                irTimer = 0;
            } else if (++irTimer >= IR_SEQ_TIMEOUT_MS) {
                irState = 0;
            }
            break;

        case 2:                           /* IR2 truoc, cho IR1 => di RA */
            if (ir1Blocked) {
                totalOut++;
                if (customerCount > 0) customerCount--;
                irState = 3;
                irTimer = 0;
            } else if (++irTimer >= IR_SEQ_TIMEOUT_MS) {
                irState = 0;
            }
            break;

        case 3:                           /* cho ca 2 tia thong lien tuc roi moi dem tiep */
            if (!ir1Blocked && !ir2Blocked) {
                if (++irTimer >= IR_CLEAR_HOLD_MS) irState = 0;
            } else {
                irTimer = 0;
            }
            break;

        default:
            irState = 0;
            break;
    }
}

/* ======================= KHOI TAO ======================= */
void App_HwInit(void)
{
    MFRC522_Init();
    rc522_ver = MFRC522_ReadReg(0x37);
    Debug_Log("=== HE THONG STM32: KHOI DONG ===\r\n");
    HAL_UART_Receive_IT(&huart1, (uint8_t *)&uartRxByte, 1);
}

void App_Init(void)
{
    espMutex = osMutexNew(NULL);
    simQueue = osMessageQueueNew(4, sizeof(SimMsg), NULL);
}

/* ======================= THONG BAO CHU CUA HANG ======================= */
/* Diem DUY NHAT quyet dinh co nhan tin + goi dien hay khong: chi khi DONG CUA */
static void Notify_Owner(const char *text)
{
    SimMsg m;
    if (!storeClosed) return;                        /* dang mo cua: khong nhan tin, khong goi */
    if (simQueue == NULL) return;
    strncpy(m.text, text, sizeof(m.text) - 1);
    m.text[sizeof(m.text) - 1] = '\0';
    m.call = SIM_SMS_AND_CALL;
    osMessageQueuePut(simQueue, &m, 0, 0);           /* day hang doi thi bo, khong chan task */
}

/* ======================= DOC THE RFID O CONG RA ======================= */
static void Rfid_Poll(void)
{
    static char     lastUid[9] = "";
    static uint32_t lastReport = 0;
    uint8_t u[16];

    if (MFRC522_Check(u) == MI_OK) {
        char     s[9];
        uint32_t now = HAL_GetTick();

        snprintf(s, sizeof(s), "%02X%02X%02X%02X", u[0], u[1], u[2], u[3]);

        taskENTER_CRITICAL();
        strcpy(rfidUidStr, s);
        taskEXIT_CRITICAL();
        rfidTimer = now;
        rfidActive = 1;

        /* Cung mot the: chi gui lai sau RFID_REPORT_MS */
        if (strcmp(s, lastUid) != 0 || (now - lastReport) >= RFID_REPORT_MS) {
            char f[24];
            strcpy(lastUid, s);
            lastReport = now;

            snprintf(f, sizeof(f), "RFID,%s", s);
            Esp_SendFrame(f);
        }
    }
}

/* ======================= TASK 1: AN NINH + RFID ======================= */
void App_AlarmTask(void)
{
    uint8_t  intrusionActive = 0, smokeActive = 0;
    uint8_t  hasIntrusion = 0, hasSmoke = 0;
    uint32_t intrusionSince = 0, smokeSince = 0;
    uint32_t lastIntrusion = 0, lastSmoke = 0;
    uint32_t lastRfidPoll = 0;

    for (;;) {
        uint32_t now = HAL_GetTick();

        /* 1. Doc cam bien an ninh */
        smokeDetected  = (HAL_GPIO_ReadPin(SMOKE_PORT, SMOKE_PIN) == GPIO_PIN_RESET);
        doorOpened     = (HAL_GPIO_ReadPin(DOOR_PORT, DOOR_PIN) == GPIO_PIN_SET);
        motionDetected = (HAL_GPIO_ReadPin(PIR_PORT, PIR_PIN) == GPIO_PIN_SET);

        /* 2. Doc the RFID o cong ra (moi RFID_POLL_MS) */
        if ((now - lastRfidPoll) >= RFID_POLL_MS) {
            lastRfidPoll = now;
            Rfid_Poll();
            now = HAL_GetTick();
        }

        /* 3. Xam nhap: dong cua + cua mo + co chuyen dong, lien tuc du lau */
        if (storeClosed && doorOpened && motionDetected) {
            if (!intrusionActive) { intrusionActive = 1; intrusionSince = now; }
            if ((now - intrusionSince) >= INTRUSION_CONFIRM_MS &&
                (!hasIntrusion || (now - lastIntrusion) >= ALERT_COOLDOWN_MS)) {
                hasIntrusion = 1;
                lastIntrusion = now;
                Esp_SendFrame("ALERT,INTRUSION");
                Notify_Owner("CANH BAO: Cua mo va co chuyen dong (nghi xam nhap)");
            }
        } else {
            intrusionActive = 0;
        }

        /* 4. Khoi/gas: bao ca ngay lan dem (coi + dashboard), nhung chi nhan tin/goi khi dong cua */
        if (smokeDetected && now >= SMOKE_WARMUP_MS) {
            if (!smokeActive) { smokeActive = 1; smokeSince = now; }
            if ((now - smokeSince) >= SMOKE_CONFIRM_MS &&
                (!hasSmoke || (now - lastSmoke) >= ALERT_COOLDOWN_MS)) {
                hasSmoke = 1;
                lastSmoke = now;
                Esp_SendFrame("ALERT,SMOKE");
                Notify_Owner("CANH BAO: Phat hien khoi/gas tai cua hang!");
            }
        } else {
            smokeActive = 0;
        }

        /* 5. Coi (PA1) + den (PA4) */
        if (smokeDetected || rfidActive) {
            HAL_GPIO_WritePin(BUZZER_PORT, BUZZER_PIN, GPIO_PIN_SET);
            HAL_GPIO_WritePin(ALARM_LED_PORT, ALARM_LED_PIN, GPIO_PIN_SET);
            if (rfidActive && (now - rfidTimer) > RFID_SIREN_MS) {
                rfidActive = 0;
                taskENTER_CRITICAL();
                strcpy(rfidUidStr, "None");
                taskEXIT_CRITICAL();
            }
        } else if (storeClosed && doorOpened && motionDetected) {
            GPIO_PinState on = (((now / 300U) % 2U) == 0U) ? GPIO_PIN_SET : GPIO_PIN_RESET;
            HAL_GPIO_WritePin(BUZZER_PORT, BUZZER_PIN, on);
            HAL_GPIO_WritePin(ALARM_LED_PORT, ALARM_LED_PIN, on);
        } else {
            HAL_GPIO_WritePin(BUZZER_PORT, BUZZER_PIN, GPIO_PIN_RESET);
            HAL_GPIO_WritePin(ALARM_LED_PORT, ALARM_LED_PIN, GPIO_PIN_RESET);
        }

        osDelay(20);
    }
}

/* ======================= TASK 2: DEM KHACH (IR, 1 ms) ======================= */
void App_IrTask(void)
{
    TickType_t lastWake = xTaskGetTickCount();

    for (;;) {
        vTaskDelayUntil(&lastWake, pdMS_TO_TICKS(1));
#if IR_COUNT_NEEDS_DOOR
        irCountEnabled = (!storeClosed) ? 1U : 0U;
#else
        irCountEnabled = storeClosed ? 0U : 1U;
#endif
        IR_Process();
    }
}

/* ======================= TASK 3: GIAO TIEP ESP32 ======================= */
void App_CommTask(void)
{
    uint32_t lastSts = 0;
    uint8_t  irWarned = 0;
    char     line[RX_LINE_LEN];

    for (;;) {
        uint32_t now = HAL_GetTick();

        /* Xu ly cac dong lenh da nhan */
        while (rxTail != rxHead) {
            memcpy(line, rxQ[rxTail], RX_LINE_LEN);
            rxTail = (uint8_t)((rxTail + 1U) % RX_Q_LEN);
            Process_Esp_Line(line);
        }

        /* Phong khi UART nhan bi dung thi bat nghe lai */
        if (huart1.RxState == HAL_UART_STATE_READY) {
            HAL_UART_Receive_IT(&huart1, (uint8_t *)&uartRxByte, 1);
        }

        /* Gui trang thai moi 1 giay */
        if ((now - lastSts) >= 1000U) {
            char payload[130];
            char uid[20];

            lastSts = now;
            taskENTER_CRITICAL();
            memcpy(uid, rfidUidStr, sizeof(uid));
            taskEXIT_CRITICAL();

            snprintf(payload, sizeof(payload),
                     "STS,SMOKE=%d,DOOR=%d,PIR=%d,CNT=%d,RFID=%s,NIGHT=%d,SIM=%d,TIN=%lu,TOUT=%lu",
                     smokeDetected ? 1 : 0,
                     doorOpened ? 1 : 0,
                     motionDetected ? 1 : 0,
                     (int)customerCount,
                     uid,
                     storeClosed ? 1 : 0,
                     Sim_IsReady() ? 1 : 0,
                     (unsigned long)totalIn,
                     (unsigned long)totalOut);
            Esp_SendFrame(payload);

            if (irTickCount == 0 && !irWarned && now > 3000U) {
                irWarned = 1;
                Debug_Log("[IR] IrTask chua chay -> khong dem duoc khach\r\n");
            }
        }
        osDelay(20);
    }
}

/* ======================= TASK 4: SIM (uu tien thap nhat) ======================= */
void App_SimTask(void)
{
    SimMsg m;

    Sim_Init_Module(&huart2);        /* cho module SIM len mang (toi da ~15 s), chi chan rieng task nay */
    Debug_Log(Sim_IsReady() ? "[SIM] san sang\r\n" : "[SIM] chua phan hoi, se thu lai khi can\r\n");
    Debug_Log("=== KHOI DONG HOAN TAT ===\r\n");

    for (;;) {
        if (osMessageQueueGet(simQueue, &m, NULL, 200) == osOK) {
            Sim_Alert(m.text, m.call);                /* nhan tin + goi dien, chan vai giay */
        }
        Sim_Process_Call_Timeout(HAL_GetTick());      /* tu cup may khi het thoi gian goi */
    }
}