// xbox/xbox_safe_mode.h -- crash-loop safe mode.
//
// A title that crashes during boot on real hardware is very hard to diagnose
// from a couch: the app dies, the console returns to the dashboard, and there
// is no log reachable without a PC. This guard makes a crash loop recoverable
// on the console itself.
//
//   Arm(stage)  called BEFORE guest code. Writes an attempt marker to
//               LocalState. If a marker was already there it came from a
//               launch that never got healthy, so the attempt count grows.
//   TickHealthyFrame()  after N seconds of stable frames the marker is
//               deleted, which resets the count: the next launch is normal.
//
// Consecutive crashes therefore accumulate in the file itself, across process
// lifetimes, which an in-memory counter cannot do (each launch is a new
// process). `LoadState()` reports the count so the shell can enter SAFE MODE:
// last-known-good settings, risky options forced off, and the stage that was
// reached printed on screen -- turning "it crash-loops and I cannot get in"
// into "it came up in safe mode and told me where".
//
// Derived from templates/xbox_safe_mode.h in youdedend/xbox-uwp-playbook.
#pragma once

#ifdef _WIN32

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <fileapifromapp.h>

namespace xbox::recovery {

// What a previous launch left behind.
struct BootGuardState {
    bool     crashedLastRun = false;  // a marker file exists
    int      consecutive    = 0;      // launches in a row that never got healthy
    std::string stage;                // last stage the dead launch reached
};

class BootGuard {
public:
    explicit BootGuard(const std::wstring& localStateDir)
        : m_flagPath(localStateDir + L"\\boot_guard.flag") {}

    // Read the marker without modifying it. Safe to call any time.
    BootGuardState LoadState() const noexcept {
        BootGuardState st;
        std::string text = ReadAll();
        if (text.empty()) return st;
        st.crashedLastRun = true;
        st.stage = Field(text, "stage");
        const std::string n = Field(text, "attempts");
        if (!n.empty()) {
            const int v = std::atoi(n.c_str());
            if (v > 0) st.consecutive = v;
        }
        if (st.consecutive == 0) st.consecutive = 1;  // marker with no counter
        return st;
    }

    // Safe mode once this many launches in a row have died. The default of 2
    // means: first launch arms, dies; second arms, dies; third enters safe mode.
    bool ShouldEnterSafeMode(int threshold = 2) const noexcept {
        const BootGuardState st = LoadState();
        return st.crashedLastRun && st.consecutive >= (threshold < 1 ? 1 : threshold);
    }

    // Arm before guest code. Increments the persisted attempt count.
    void Arm(const char* stage = "game_boot") noexcept {
        const BootGuardState prev = LoadState();
        m_attempts = prev.crashedLastRun ? prev.consecutive + 1 : 1;
        m_armedTickMs = GetTickCount64();
        m_cleared = false;

        char buf[192];
        std::snprintf(buf, sizeof buf, "attempts=%d\nstage=%s\n", m_attempts,
                      stage ? stage : "boot");
        WriteThrough(buf);
    }

    // Call once per presented frame; disarms after `healthyMs` of stable play.
    void TickHealthyFrame(uint64_t healthyMs = 15000) noexcept {
        if (m_cleared || m_armedTickMs == 0) return;
        if (GetTickCount64() - m_armedTickMs >= healthyMs) Clear();
    }

    // Resets the loop: the next launch is treated as a first launch.
    void Clear() noexcept {
        DeleteFileFromAppW(m_flagPath.c_str());
        m_cleared = true;
    }

    bool Armed() const noexcept { return m_armedTickMs != 0 && !m_cleared; }
    int  Attempts() const noexcept { return m_attempts; }

private:
    // Whole file as text; empty when there is no marker (also on any error --
    // a guard that cannot read its marker must behave like a first launch).
    std::string ReadAll() const {
        std::string out;
        CREATEFILE2_EXTENDED_PARAMETERS params{};
        params.dwSize = sizeof params;
        HANDLE h = CreateFile2FromAppW(m_flagPath.c_str(), GENERIC_READ,
                                       FILE_SHARE_READ | FILE_SHARE_WRITE, OPEN_EXISTING, &params);
        if (h == INVALID_HANDLE_VALUE) return out;
        char buf[256];
        DWORD rd = 0;
        if (ReadFile(h, buf, sizeof buf, &rd, nullptr) && rd > 0) out.assign(buf, rd);
        CloseHandle(h);
        return out;
    }

    static std::string Field(const std::string& text, const char* key) {
        const std::string k = std::string(key) + "=";
        const size_t at = text.find(k);
        if (at == std::string::npos) return {};
        size_t i = at + k.size();
        size_t j = i;
        while (j < text.size() && text[j] != '\n' && text[j] != '\r') j++;
        return text.substr(i, j - i);
    }

    // Write-through: the marker has to survive the crash it is meant to record.
    void WriteThrough(const char* text) const noexcept {
        CREATEFILE2_EXTENDED_PARAMETERS params{};
        params.dwSize = sizeof params;
        params.dwFileAttributes = FILE_ATTRIBUTE_NORMAL;
        params.dwFileFlags = FILE_FLAG_WRITE_THROUGH;
        HANDLE h = CreateFile2FromAppW(m_flagPath.c_str(), GENERIC_WRITE, 0, CREATE_ALWAYS, &params);
        if (h == INVALID_HANDLE_VALUE) return;
        const DWORD len = static_cast<DWORD>(std::strlen(text));
        DWORD written = 0;
        WriteFile(h, text, len, &written, nullptr);
        FlushFileBuffers(h);
        CloseHandle(h);
    }

    std::wstring m_flagPath;
    uint64_t     m_armedTickMs = 0;
    int          m_attempts     = 0;
    bool         m_cleared      = false;
};

} // namespace xbox::recovery

#endif // _WIN32
