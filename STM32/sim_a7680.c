#include "sim_a7680.h"
#include <string.h>
#include <stdio.h>

static UART_HandleTypeDef *s_huart;
static uint8_t  simReady   = 0;
static uint8_t  callActive = 0;
static uint32_t callStart  = 0;

/* Gui chuoi tho qua UART */
static void Sim_Send(const char *s)
{
    HAL_UART_Transmit(s_huart, (uint8_t *)s, (uint16_t)strlen(s), 200);
}

/* Bo het du lieu cu dang cho trong UART */
static void Sim_Flush(void)
{
    uint8_t c;
    while (HAL_UART_Receive(s_huart, &c, 1, 5) == HAL_OK) { }
}

/* Cho chuoi 'expect' xuat hien trong phan hoi. 1 = thay, 0 = loi hoac het gio */
static int Sim_Wait(const char *expect, uint32_t timeout_ms)
{
    char buf[128];
    uint16_t n = 0;
    uint32_t t0 = HAL_GetTick();
    buf[0] = '\0';

    while ((HAL_GetTick() - t0) < timeout_ms) {
        uint8_t c;
        if (HAL_UART_Receive(s_huart, &c, 1, 10) == HAL_OK) {
            if (n >= sizeof(buf) - 1) {          /* day: bo nua dau, giu nua cuoi */
                memmove(buf, buf + 64, n - 64);
                n -= 64;
            }
            buf[n++] = (char)c;
            buf[n] = '\0';
            if (strstr(buf, expect) != NULL) return 1;
            if (strstr(buf, "ERROR") != NULL)  return 0;
        }
    }
    return 0;
}

/* Gui lenh AT roi cho ket qua */
static int Sim_Cmd(const char *cmd, const char *expect, uint32_t timeout_ms)
{
    Sim_Flush();
    Sim_Send(cmd);
    Sim_Send("\r");
    return Sim_Wait(expect, timeout_ms);
}

/* Danh thuc module: gui "AT" toi khi co OK (toi da ~15 s), roi cau hinh */
static int Sim_Init(void)
{
    int ok = 0;
    for (int i = 0; i < 15; i++) {
        if (Sim_Cmd("AT", "OK", 1000)) { ok = 1; break; }
    }
    if (!ok) return 0;
    Sim_Cmd("ATE0", "OK", 1000);        /* tat echo */
    Sim_Cmd("AT+CMGF=1", "OK", 1000);   /* SMS dang text */
    return 1;
}

/* Gui 1 SMS. Tra ve 0 neu khong co dau nhac '>' (chua gui gi), 1 neu da gui noi dung di */
static int Sim_SendSms(const char *text)
{
    char cmd[48];
    uint8_t ctrlZ = 0x1A;
    uint8_t esc   = 0x1B;

    snprintf(cmd, sizeof(cmd), "AT+CMGS=\"%s\"", SIM_PHONE);
    if (!Sim_Cmd(cmd, ">", 5000)) {
        HAL_UART_Transmit(s_huart, &esc, 1, 100);     /* huy lenh dang cho */
        return 0;
    }
    Sim_Send(text);
    HAL_UART_Transmit(s_huart, &ctrlZ, 1, 100);       /* Ctrl+Z: ket thuc noi dung va gui */
    Sim_Wait("+CMGS:", 20000);
    return 1;
}

void Sim_Init_Module(UART_HandleTypeDef *huart)
{
    s_huart = huart;
    simReady = (uint8_t)Sim_Init();
}

int Sim_IsReady(void)
{
    return simReady;
}

/* Gui SMS canh bao va goi dien neu yeu cau */
void Sim_Alert(const char *text, int call)
{
    char cmd[48];

    if (!simReady) simReady = (uint8_t)Sim_Init();
    if (!simReady) {
        return;
    }

    Sim_Cmd("AT+CMGF=1", "OK", 1000);     /* gui lai phong khi module vua reset */

    if (!Sim_SendSms(text)) {
        /* Chua gui duoc gi (thuong do module vua reset): khoi tao lai va thu them 1 lan */
        simReady = (uint8_t)Sim_Init();
        if (simReady) {
            Sim_SendSms(text);
        }
    }

    if (call && simReady) {
        snprintf(cmd, sizeof(cmd), "ATD%s;", SIM_PHONE);
        Sim_Cmd(cmd, "OK", 3000);
        callActive = 1;
        callStart  = HAL_GetTick();
    }
}

/* Tu dong cup may sau SIM_CALL_RING_MS */
void Sim_Process_Call_Timeout(uint32_t currentTick)
{
    /* Khong dung currentTick: gia tri nay do main lay TRUOC khi Sim_Alert chan vai giay,
       nen co the nho hon callStart va phep tru bi tran so => cup may ngay lap tuc.
       Doc lai HAL_GetTick() tai day. */
    (void)currentTick;

    if (callActive && (HAL_GetTick() - callStart) >= SIM_CALL_RING_MS) {
        Sim_Send("ATH\r");
        callActive = 0;
    }
}