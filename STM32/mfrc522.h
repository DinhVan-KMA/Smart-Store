#ifndef __MFRC522_H
#define __MFRC522_H

#include "main.h"

// Tr?ng thái tr? v? khi giao ti?p RFID
#define MI_OK       0
#define MI_NOTAGERR 1
#define MI_ERR      2

// Các l?nh co b?n c?a MFRC522
#define PCD_IDLE       0x00
#define PCD_AUTHENT    0x0E
#define PCD_RECEIVE    0x08
#define PCD_TRANSMIT   0x04
#define PCD_TRANSCEIVE 0x0C
#define PCD_RESETPHASE 0x0F
#define PCD_CALCCRC    0x03

// Các mã l?nh PICC (Command)
#define PICC_REQIDL    0x26
#define PICC_ANTICOLL  0x93
#define PICC_REQALL 0x52
// Khai báo các hàm giao ti?p
void MFRC522_Init(void);
unsigned char MFRC522_ReadReg(unsigned char addr);  
char MFRC522_Request(unsigned char reqMode, unsigned char *TagType);
char MFRC522_Anticoll(unsigned char *serNum);
char MFRC522_Check(unsigned char *id);

#endif