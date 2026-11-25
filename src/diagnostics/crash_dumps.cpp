#include "diagnostics/crash_dumps.h"

#include "common/module_path.h"

#include <dbghelp.h>

#include <atomic>
#include <cstdio>
#include <cwchar>
#include <iterator>
#include <string>

namespace novafix::diagnostics::crash_dumps {
namespace {

using ExceptionFilter = LPTOP_LEVEL_EXCEPTION_FILTER;
using MiniDumpWriteDumpFn = BOOL(WINAPI*)(
    HANDLE, DWORD, HANDLE, MINIDUMP_TYPE, PMINIDUMP_EXCEPTION_INFORMATION,
    PMINIDUMP_USER_STREAM_INFORMATION, PMINIDUMP_CALLBACK_INFORMATION);

std::atomic<ExceptionFilter> g_previousFilter{};
std::atomic<MiniDumpWriteDumpFn> g_miniDumpWriteDump{};
wchar_t g_dumpDirectory[1024]{};
volatile LONG g_dumpOwnerTid{};

void CacheDumpSetup(HMODULE module) {
    if (module && g_dumpDirectory[0] == L'\0') {
        const std::wstring moduleFile = path::ModuleFile(module);
        const std::wstring directory = path::Directory(moduleFile);
        if (!directory.empty()) {
            _snwprintf_s(g_dumpDirectory, std::size(g_dumpDirectory), _TRUNCATE,
                         L"%ls\\NovaFixCrashDumps", directory.c_str());
        }
    }
    if (!g_miniDumpWriteDump.load(std::memory_order_acquire)) {
        HMODULE dbghelp = GetModuleHandleW(L"dbghelp.dll");
        if (!dbghelp) dbghelp = LoadLibraryW(L"dbghelp.dll");
        if (dbghelp) {
            auto writeDump = reinterpret_cast<MiniDumpWriteDumpFn>(
                GetProcAddress(dbghelp, "MiniDumpWriteDump"));
            if (writeDump) {
                g_miniDumpWriteDump.store(writeDump, std::memory_order_release);
            }
        }
    }
}

void FormatCrashFileStem(const wchar_t* directory, wchar_t* output,
                         std::size_t outputChars) {
    SYSTEMTIME time{};
    GetLocalTime(&time);
    _snwprintf_s(output, outputChars, _TRUNCATE,
                 L"%ls\\NovaFixCrash-%04u%02u%02u-%02u%02u%02u-%lu-%lu",
                 directory, time.wYear, time.wMonth, time.wDay, time.wHour,
                 time.wMinute, time.wSecond, GetCurrentProcessId(),
                 GetCurrentThreadId());
}

const wchar_t* AccessOperation(const EXCEPTION_RECORD* record) {
    if (!record || record->ExceptionCode != EXCEPTION_ACCESS_VIOLATION ||
        record->NumberParameters < 1) {
        return L"n/a";
    }
    switch (record->ExceptionInformation[0]) {
    case 0:
        return L"read";
    case 1:
        return L"write";
    case 8:
        return L"execute";
    default:
        return L"unknown";
    }
}

void WriteCrashReport(const wchar_t* file, EXCEPTION_POINTERS* pointers,
                      bool dumpWritten, DWORD dumpError) {
    HANDLE output = CreateFileW(file, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                                CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (output == INVALID_HANDLE_VALUE) return;

    const EXCEPTION_RECORD* record = pointers ? pointers->ExceptionRecord : nullptr;
    const unsigned long code = record ? record->ExceptionCode : 0;
    const void* address = record ? record->ExceptionAddress : nullptr;
    const ULONG_PTR target =
        record && record->ExceptionCode == EXCEPTION_ACCESS_VIOLATION &&
                record->NumberParameters >= 2
            ? record->ExceptionInformation[1]
            : 0;

    static wchar_t text[2048]{};
    const CONTEXT* context = pointers ? pointers->ContextRecord : nullptr;
    _snwprintf_s(
        text, std::size(text), _TRUNCATE,
        L"NovaFix fatal exception\r\n"
        L"Process: %lu\r\nThread: %lu\r\n"
        L"Code: 0x%08lX\r\nAddress: %p\r\n"
        L"Access: %ls\r\nAccess target: 0x%08lX\r\n"
        L"EIP: 0x%08lX\r\nESP: 0x%08lX\r\nEBP: 0x%08lX\r\n"
        L"EAX: 0x%08lX\r\nEBX: 0x%08lX\r\nECX: 0x%08lX\r\n"
        L"EDX: 0x%08lX\r\nESI: 0x%08lX\r\nEDI: 0x%08lX\r\n"
        L"Dump written: %d\r\nDump error: %lu\r\n",
        GetCurrentProcessId(), GetCurrentThreadId(), code, address,
        AccessOperation(record), static_cast<unsigned long>(target),
        context ? context->Eip : 0, context ? context->Esp : 0,
        context ? context->Ebp : 0, context ? context->Eax : 0,
        context ? context->Ebx : 0, context ? context->Ecx : 0,
        context ? context->Edx : 0, context ? context->Esi : 0,
        context ? context->Edi : 0, dumpWritten ? 1 : 0, dumpError);

    constexpr wchar_t kUtf16Bom = 0xFEFF;
    DWORD bytesWritten{};
    WriteFile(output, &kUtf16Bom, sizeof(kUtf16Bom), &bytesWritten, nullptr);
    WriteFile(output, text,
              static_cast<DWORD>(std::wcslen(text) * sizeof(wchar_t)),
              &bytesWritten, nullptr);
    FlushFileBuffers(output);
    CloseHandle(output);
}

LONG WINAPI CrashFilter(EXCEPTION_POINTERS* pointers) {
    const LONG tid = static_cast<LONG>(GetCurrentThreadId());
    const LONG ownerTid = InterlockedCompareExchange(&g_dumpOwnerTid, tid, 0);
    if (ownerTid != 0) {
        if (ownerTid == tid) {
            // Re-entrant fault on the thread writing the dump: fail fast.
            return EXCEPTION_CONTINUE_SEARCH;
        }
        // Wait for the active dump to complete instead of terminating mid-write.
        for (int waited = 0; waited < 1000 &&
             InterlockedCompareExchange(&g_dumpOwnerTid, 0, 0) != 0;
             ++waited) {
            Sleep(10);
        }
        return EXCEPTION_CONTINUE_SEARCH;
    }

    bool dumpWritten = false;
    DWORD dumpError = ERROR_SUCCESS;
    if (g_dumpDirectory[0] != L'\0' &&
        (CreateDirectoryW(g_dumpDirectory, nullptr) ||
         GetLastError() == ERROR_ALREADY_EXISTS)) {
        static wchar_t stem[1200]{};
        static wchar_t dumpFile[1216]{};
        static wchar_t reportFile[1216]{};
        FormatCrashFileStem(g_dumpDirectory, stem, std::size(stem));
        _snwprintf_s(dumpFile, std::size(dumpFile), _TRUNCATE, L"%ls.dmp", stem);
        _snwprintf_s(reportFile, std::size(reportFile), _TRUNCATE, L"%ls.txt", stem);

        const MiniDumpWriteDumpFn writeDump =
            g_miniDumpWriteDump.load(std::memory_order_acquire);
        if (!writeDump) {
            dumpError = ERROR_PROC_NOT_FOUND;
        } else {
            HANDLE output =
                CreateFileW(dumpFile, GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                            CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (output == INVALID_HANDLE_VALUE) {
                dumpError = GetLastError();
            } else {
                MINIDUMP_EXCEPTION_INFORMATION exceptionInfo{
                    GetCurrentThreadId(), pointers, FALSE};
                constexpr MINIDUMP_TYPE flags = static_cast<MINIDUMP_TYPE>(
                    MiniDumpWithDataSegs | MiniDumpWithIndirectlyReferencedMemory |
                    MiniDumpWithHandleData | MiniDumpWithUnloadedModules |
                    MiniDumpWithThreadInfo);
                dumpWritten = writeDump(
                                  GetCurrentProcess(), GetCurrentProcessId(), output,
                                  flags, &exceptionInfo, nullptr, nullptr) != FALSE;
                if (!dumpWritten) dumpError = GetLastError();
                FlushFileBuffers(output);
                CloseHandle(output);
            }
        }
        WriteCrashReport(reportFile, pointers, dumpWritten, dumpError);
    }

    InterlockedExchange(&g_dumpOwnerTid, 0);
    const ExceptionFilter previous =
        g_previousFilter.load(std::memory_order_acquire);
    if (previous && previous != &CrashFilter) return previous(pointers);
    return EXCEPTION_CONTINUE_SEARCH;
}

} // namespace

void Install(HMODULE module) {
    CacheDumpSetup(module);

    const ExceptionFilter previous = SetUnhandledExceptionFilter(&CrashFilter);
    if (previous != &CrashFilter) {
        g_previousFilter.store(previous, std::memory_order_release);
    }
}

} // namespace novafix::diagnostics::crash_dumps
