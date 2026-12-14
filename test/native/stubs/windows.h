#pragma once

#include <cstdint>
#include "win_submission.h"

using DWORD = unsigned;
using SIZE_T = uint32_t;

#define MEM_COMMIT     0x00001000u
#define MEM_RESERVE    0x00002000u
#define PAGE_READWRITE 0x04u
#define ERROR_NOT_ENOUGH_MEMORY 8u

void* VirtualAlloc(void*, SIZE_T size, unsigned, unsigned);
