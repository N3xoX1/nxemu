#pragma once

#include "module_base.h"

class ModuleNotification :
    public IModuleNotification
{
public:

    //IModuleNotification
    void DisplayError(const char * message, const char * title) override;
    NotificationResponse Query(const char * message, const char * title) override;
    void BreakPoint(const char * fileName, uint32_t lineNumber) override;
    void AssertFailed(const char * fileName, uint32_t lineNumber, const char * function, const char * message) override;
    void UnreachableCode(const char * fileName, uint32_t lineNumber, const char * function, const char * message) override;
};