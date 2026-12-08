#pragma once
#include <string>

namespace xbox::logs {
/* Invoke exactly once per PROCESS, before opening either LocalState log.
 * Never truncate on rename failure: preserve diagnostics and continue append.
 * FromApp uses the same AppContainer file namespace as the log open. */
inline void RotateStartupLogs(std::wstring const& dir, unsigned long (&errors)[2]) {
    const wchar_t* current[] = { L"ds_boot.log", L"ds_runtime.log" };
    const wchar_t* previous[] = { L"ds_boot_prev.log", L"ds_runtime_prev.log" };
    for (int i = 0; i < 2; ++i) {
        const auto src = dir + L"\\" + current[i];
        const auto dst = dir + L"\\" + previous[i];
        errors[i] = 0;
        if (!MoveFileFromAppW(src.c_str(), dst.c_str())) {
            /* MoveFileFromAppW cannot replace. Use the supported FromApp
             * replace operation when the previous generation exists. */
            auto error = GetLastError();
            if (error == ERROR_ALREADY_EXISTS || error == ERROR_FILE_EXISTS) {
                if (ReplaceFileFromAppW(dst.c_str(), src.c_str(), nullptr, 0, nullptr, nullptr))
                    continue;
                error = GetLastError();
            }
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                errors[i] = error;
        }
    }
}
}
