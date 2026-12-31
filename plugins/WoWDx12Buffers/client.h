#pragma once
#include <windows.h>

struct Client
{
    UINT_PTR base;
    DWORD image, bytes, rva;
    char version[44], sha[65];
};

const char* ReadClient(Client& client);
const char* CheckExperimentalAMD();
