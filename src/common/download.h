#pragma once
// Downloads for the tools fetched on demand (FFmpeg for the launcher's lossless video dump), and this build's version.
#include <cstdint>
#include <filesystem>
#include <functional>
#include <string>

namespace download {

const char* Version();  // this build's version, e.g. "1.8.1"

// an HTTPS download to a file, kept only when its SHA-256 (lower-case hex) matches; progress gets the bytes so far
// and the total (0 when unknown)
bool Download(const std::string& url, const std::filesystem::path& to, const std::string& sha256,
              const std::function<void(uint64_t, uint64_t)>& progress, std::string& err);
// Public Google Drive asset archive. No published checksum is available; callers must validate the archive.
// Progress returns false to cancel. The target must be in a private staging directory.
bool DriveFile(const std::string& id, const std::filesystem::path& to,
               const std::function<bool(uint64_t, uint64_t)>& progress, std::string& err);
// a zip unpacked into dir with Windows' tar.exe; only: one member's path inside the zip, empty for all
bool Unpack(const std::filesystem::path& zip, const std::filesystem::path& dir, const std::wstring& only = {});

}  // namespace download
