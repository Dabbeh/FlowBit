#pragma once

#include <winsock2.h>
#include <iphlpapi.h>
#include <vector>

namespace net {

template<class Table, class Read, class Visit>
bool visitSocketTable(Read read, Visit visit)
{
    DWORD size = 0;
    for (int attempt = 0; attempt < 3; ++attempt) {
        std::vector<BYTE> buffer(size);
        const DWORD result = read(buffer.empty() ? nullptr : buffer.data(), &size);
        if (result == ERROR_INSUFFICIENT_BUFFER)
            continue;
        if (result != NO_ERROR || buffer.empty())
            return false;
        const auto *table = reinterpret_cast<const Table *>(buffer.data());
        for (DWORD i = 0; i < table->dwNumEntries; ++i)
            visit(table->table[i]);
        return true;
    }
    return false;
}

template<class Table, class Visit>
bool visitTcpTable(ULONG family, Visit visit)
{
    return visitSocketTable<Table>([family](void *buffer, DWORD *size) {
        return GetExtendedTcpTable(buffer, size, FALSE, family, TCP_TABLE_OWNER_PID_ALL, 0);
    }, [&](const auto &row) {
        if (row.dwState == MIB_TCP_STATE_ESTAB)
            visit(row);
    });
}

} // namespace net
