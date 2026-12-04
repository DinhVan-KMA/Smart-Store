#ifndef SIM_A7680_H
#define SIM_A7680_H

#include "main.h"
#include <stdint.h>

/* So dien thoai nhan canh bao (SMS + cuoc goi). Doi cho dung so cua ban. */
#define SIM_PHONE            "+84559135185"

/* Thoi gian do chuong toi da truoc khi tu cup may */
#define SIM_CALL_RING_MS     60000UL

/* Cac ham cung cap cho main.c */
void Sim_Init_Module(UART_HandleTypeDef *huart);   /* goi 1 lan luc khoi dong (cho toi ~15 s) */
int  Sim_IsReady(void);                            /* 1 = module da tra loi AT */
void Sim_Alert(const char *text, int call);        /* gui SMS roi (call = 1) goi dien. HAM NAY CHAN vai giay */
void Sim_Process_Call_Timeout(uint32_t currentTick); /* goi moi vong lap de tu cup may */

#endif /* SIM_A7680_H */