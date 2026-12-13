// Downloads for the tools fetched on demand (the launcher's dump fetches FFmpeg): an HTTPS GET with WinHTTP, kept only
// when its SHA-256 matches, and a zip unpacked with Windows' own tar.exe. The game itself is never updated from here.
#include "download.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

#include <bcrypt.h>
#include <winhttp.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <functional>
#include <vector>

#include "core/log.h"

#ifndef CS_VERSION
#define CS_VERSION "0.0.0"
#endif

namespace fs = std::filesystem;

namespace download {

namespace {

std::wstring Wide(const std::string& s) {
    int n = MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), nullptr, 0);
    std::wstring w(n, L'\0');
    MultiByteToWideChar(CP_UTF8, 0, s.data(), int(s.size()), w.data(), n);
    return w;
}

// SHA-256 with Windows' CNG, fed as the download comes
struct Sha256 {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    Sha256() {
        if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) == 0)
            BCryptCreateHash(alg, &hash, nullptr, 0, nullptr, 0, 0);
    }
    ~Sha256() {
        if (hash) BCryptDestroyHash(hash);
        if (alg) BCryptCloseAlgorithmProvider(alg, 0);
    }
    void Add(const void* p, size_t n) {
        if (hash) BCryptHashData(hash, PUCHAR(p), ULONG(n), 0);
    }
    std::string Hex() {
        unsigned char d[32];
        if (!hash || BCryptFinishHash(hash, d, sizeof d, 0) != 0) return {};
        char s[65];
        for (int i = 0; i < 32; i++) std::snprintf(s + i * 2, 3, "%02x", d[i]);
        return s;
    }
};

// an HTTPS GET; each chunk goes to sink with the total size when the server gave one. Redirects (GitHub's downloads
// go to its file servers) are followed by WinHTTP.
bool Get(const std::wstring& url, const std::function<bool(const char*, size_t, uint64_t)>& sink, std::string& err) {
    URL_COMPONENTS uc{sizeof(uc)};
    wchar_t host[256] = {}, path[2048] = {};
    uc.lpszHostName = host;
    uc.dwHostNameLength = DWORD(std::size(host));
    uc.lpszUrlPath = path;
    uc.dwUrlPathLength = DWORD(std::size(path));
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &uc)) {
        err = "bad address";
        return false;
    }
    std::wstring agent = L"CrimsonSkiesRecomp/" + Wide(CS_VERSION);
    HINTERNET s = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                              WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) s = WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_DEFAULT_PROXY, WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0);
    if (!s) {
        err = "no internet access (WinHTTP)";
        return false;
    }
    WinHttpSetTimeouts(s, 10000, 10000, 15000, 30000);
    HINTERNET c = WinHttpConnect(s, host, uc.nPort, 0);
    HINTERNET r = c ? WinHttpOpenRequest(c, L"GET", path, nullptr, WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES,
                                         uc.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0)
                    : nullptr;
    bool ok = false;
    if (r && WinHttpSendRequest(r, L"Accept: application/vnd.github+json\r\n", DWORD(-1), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) &&
        WinHttpReceiveResponse(r, nullptr)) {
        DWORD status = 0, len = sizeof status;
        WinHttpQueryHeaders(r, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, nullptr, &status, &len, nullptr);
        wchar_t cl[32] = {};
        DWORD cll = sizeof cl;
        uint64_t total = WinHttpQueryHeaders(r, WINHTTP_QUERY_CONTENT_LENGTH, nullptr, cl, &cll, nullptr) ? _wcstoui64(cl, nullptr, 10) : 0;
        if (status != 200) {
            err = "server answered " + std::to_string(status);
        } else {
            std::vector<char> buf(1 << 16);
            ok = true;
            for (;;) {
                DWORD got = 0;
                if (!WinHttpReadData(r, buf.data(), DWORD(buf.size()), &got)) {
                    err = "connection lost";
                    ok = false;
                    break;
                }
                if (got == 0) break;
                if (!sink(buf.data(), got, total)) {
                    err = "could not write the download";
                    ok = false;
                    break;
                }
            }
        }
    } else {
        err = "could not reach GitHub (offline?)";
    }
    if (r) WinHttpCloseHandle(r);
    if (c) WinHttpCloseHandle(c);
    WinHttpCloseHandle(s);
    return ok;
}

// runs a program hidden and waits; true when it returned 0
bool Run(std::wstring cmd) {
    STARTUPINFOW si{sizeof(si)};
    PROCESS_INFORMATION pi{};
    if (!CreateProcessW(nullptr, cmd.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi)) return false;
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 1;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hThread);
    CloseHandle(pi.hProcess);
    return code == 0;
}

}  // namespace

bool Download(const std::string& url, const fs::path& to, const std::string& sha256,
              const std::function<void(uint64_t, uint64_t)>& progress, std::string& err) {
    std::error_code ec;
    fs::create_directories(to.parent_path(), ec);
    fs::path part = to;
    part += ".part";
    Sha256 hash;
    bool ok;
    {
        std::ofstream out(part, std::ios::binary | std::ios::trunc);
        uint64_t got = 0;
        ok = out && Get(Wide(url), [&](const char* p, size_t n, uint64_t total) {
            out.write(p, std::streamsize(n));
            hash.Add(p, n);
            got += n;
            if (progress) progress(got, total);
            return bool(out);
        }, err);
    }
    if (ok && hash.Hex() != sha256) {
        err = "the download is damaged (checksum differs)";
        ok = false;
    }
    if (ok) fs::rename(part, to, ec);
    if (!ok || ec) {
        if (ok) err = "could not save " + to.filename().string();
        fs::remove(part, ec);
        return false;
    }
    return true;
}

bool Unpack(const fs::path& zip, const fs::path& dir, const std::wstring& only) {
    wchar_t sys[MAX_PATH] = L"C:\\Windows\\System32";
    GetSystemDirectoryW(sys, MAX_PATH);
    std::error_code ec;
    fs::create_directories(dir, ec);
    std::wstring cmd = L"\"" + (fs::path(sys) / "tar.exe").wstring() + L"\" -xf \"" + zip.wstring() + L"\" -C \"" +
                       dir.wstring() + L"\"";
    if (!only.empty()) cmd += L" \"" + only + L"\"";
    return Run(cmd);
}

const char* Version() { return CS_VERSION; }

}  // namespace download
