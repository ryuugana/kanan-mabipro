#pragma once
#pragma pack(push, 1)
class CAccount {
public:
    char pad_0[0x10];
    wchar_t accountName[33]; // 0x10: the login id, wide, NUL-terminated
    char pad_1[0x86];
    uint64_t localPlayerID; // 0xD8
}; // Actual Size: 0x170
#pragma pack(pop)
