#ifndef APP_H
#define APP_H

#include <stdint.h>


void App_HwInit(void);


void App_Init(void);


void App_AlarmTask(void);  
void App_IrTask(void);   
void App_CommTask(void);    
void App_SimTask(void);   


void Debug_Log(char *message);

#endif
