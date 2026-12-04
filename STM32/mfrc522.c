#include "mfrc522.h"

extern SPI_HandleTypeDef hspi1; // S? d?ng SPI1 dã c?u hình trong CubeMX

#define RC522_CS_HIGH()  HAL_GPIO_WritePin(GPIOA, GPIO_PIN_15, GPIO_PIN_SET)
#define RC522_CS_LOW()   HAL_GPIO_WritePin(GPIOA, GPIO_PIN_15, GPIO_PIN_RESET)

#define RC522_RST_HIGH() HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_SET)
#define RC522_RST_LOW()  HAL_GPIO_WritePin(GPIOB, GPIO_PIN_9, GPIO_PIN_RESET)

// Ð?c m?t thanh ghi trên RC522 qua SPI
unsigned char MFRC522_ReadReg(unsigned char addr) {
    unsigned char tx[2] = { (unsigned char)(((addr << 1) & 0x7E) | 0x80), 0x00 };
    unsigned char rx[2] = {0, 0};

    RC522_CS_LOW();
    HAL_SPI_TransmitReceive(&hspi1, tx, rx, 2, 100);
    RC522_CS_HIGH();

    return rx[1];
}
// Ghi m?t giá tr? vào thanh ghi trên RC522 qua SPI
void MFRC522_WriteReg(unsigned char addr, unsigned char val) {
    unsigned char address = (addr << 1) & 0x7E;
    
    RC522_CS_LOW();
    HAL_SPI_Transmit(&hspi1, &address, 1, 100);
    HAL_SPI_Transmit(&hspi1, &val, 1, 100);
    RC522_CS_HIGH();
}

void MFRC522_SetBitMask(unsigned char reg, unsigned char mask) {
    MFRC522_WriteReg(reg, MFRC522_ReadReg(reg) | mask);
}

void MFRC522_ClearBitMask(unsigned char reg, unsigned char mask) {
    MFRC522_WriteReg(reg, MFRC522_ReadReg(reg) & (~mask));
}

void MFRC522_AntennaOn(void) {
    unsigned char temp = MFRC522_ReadReg(0x14); // TxControlReg
    if (!(temp & 0x03)) {
        MFRC522_SetBitMask(0x14, 0x03);
    }
}

void MFRC522_Reset(void) {
    MFRC522_WriteReg(0x01, PCD_RESETPHASE); // CommandReg
}

void MFRC522_Init(void) {
   RC522_RST_LOW();  HAL_Delay(10);
    RC522_RST_HIGH(); HAL_Delay(50);
    MFRC522_Reset();  HAL_Delay(50);
    
    MFRC522_WriteReg(0x2A, 0x8D); // TModeReg
    MFRC522_WriteReg(0x2B, 0x3E); // TPrescalReg
    MFRC522_WriteReg(0x2C, 0x00); // TReloadRegHigh
    MFRC522_WriteReg(0x2D, 0x1E); // TReloadRegLow
    MFRC522_WriteReg(0x15, 0x40); // TxASKReg
    MFRC522_WriteReg(0x11, 0x3D); // ModeReg
    
    MFRC522_AntennaOn();
}

char MFRC522_ToCard(unsigned char command, unsigned char *sendData, unsigned char sendLen, unsigned char *backData, unsigned int *backLen) {
    char status = MI_ERR;
    unsigned char irqEn = 0x00;
    unsigned char waitIRq = 0x00;
    unsigned char lastBits;
    unsigned char n;
    unsigned int i;

    if (command == PCD_AUTHENT) {
        irqEn = 0x12;
        waitIRq = 0x10;
    } else if (command == PCD_TRANSCEIVE) {
        irqEn = 0x77;
        waitIRq = 0x30;
    }

    MFRC522_WriteReg(0x02, irqEn | 0x80); // InterruptIEnReg
    MFRC522_ClearBitMask(0x04, 0x80);     // ComIrqReg
    MFRC522_SetBitMask(0x0A, 0x80);       // FIFOLevelReg FlushBuffer

    MFRC522_WriteReg(0x01, PCD_IDLE);

    for (i = 0; i < sendLen; i++) {
        MFRC522_WriteReg(0x09, sendData[i]); // FIFODataReg
    }

    MFRC522_WriteReg(0x01, command);
    if (command == PCD_TRANSCEIVE) {
        MFRC522_SetBitMask(0x0D, 0x80); // StartSend
    }

    i = 2000; 
    do {
        n = MFRC522_ReadReg(0x04); // ComIrqReg
        i--;
    } while ((i != 0) && !(n & 0x01) && !(n & waitIRq));

    MFRC522_ClearBitMask(0x0D, 0x80);

    if (i != 0) {
        if (!(MFRC522_ReadReg(0x06) & 0x1B)) { // ErrorReg
            status = MI_OK;
            if (n & irqEn & 0x01) {
                status = MI_NOTAGERR;
            }
            if (command == PCD_TRANSCEIVE) {
                n = MFRC522_ReadReg(0x0A); // FIFOLevelReg
                lastBits = MFRC522_ReadReg(0x0C) & 0x07; // ControlReg
                if (lastBits) {
                    *backLen = (n - 1) * 8 + lastBits;
                } else {
                    *backLen = n * 8;
                }
                if (n == 0) n = 1;
                if (n > 16) n = 16;

                for (i = 0; i < n; i++) {
                    backData[i] = MFRC522_ReadReg(0x09);
                }
            }
        } else {
            status = MI_ERR;
        }
    }
    return status;
}

char MFRC522_Request(unsigned char reqMode, unsigned char *TagType) {
    char status;
    unsigned int backBits;
    MFRC522_WriteReg(0x0D, 0x07); // TxLastBits
    TagType[0] = reqMode;
    status = MFRC522_ToCard(PCD_TRANSCEIVE, TagType, 1, TagType, &backBits);
    if ((status != MI_OK) || (backBits != 0x10)) {
        status = MI_ERR;
    }
    return status;
}

char MFRC522_Anticoll(unsigned char *serNum) {
    char status;
    unsigned char i;
    unsigned char serNumCheck = 0;
    unsigned int unLen;

    MFRC522_WriteReg(0x0D, 0x00); // TxLastBits
    serNum[0] = PICC_ANTICOLL;
    serNum[1] = 0x20;
    status = MFRC522_ToCard(PCD_TRANSCEIVE, serNum, 2, serNum, &unLen);

    if (status == MI_OK) {
        for (i = 0; i < 4; i++) {
            serNumCheck ^= serNum[i];
        }
        if (serNumCheck != serNum[4]) {
            status = MI_ERR;
        }
    }
    return status;
}

char MFRC522_Check(unsigned char *id) {
    char status;
    status = MFRC522_Request(PICC_REQALL, id);
    if (status == MI_OK) {
        status = MFRC522_Anticoll(id);
    }
    return status;
}