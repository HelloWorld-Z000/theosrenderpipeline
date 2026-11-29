#pragma once

#include "AnrPresenter.h"
#include "../PluginPaths.h"

#include <Windows.h>
#include <bcrypt.h>

#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <string_view>
#include <vector>

namespace TheosRenderPipeline::ANR
{
    enum class RuntimeBuild
    {
        None,
        B19,
        B20,
        Custom,
    };

    struct RuntimeProbeResult
    {
        RuntimeBuild build{ RuntimeBuild::None };
        std::filesystem::path path;
        std::uint64_t size{};
        std::string sha256;
        std::string summary;
        std::string rejectionReason;

        bool Available() const { return build != RuntimeBuild::None; }
        bool SupportsHDR10() const { return build == RuntimeBuild::B20 || build == RuntimeBuild::Custom; }
    };

    namespace detail
    {
        inline bool ComputeFileSha256(const std::filesystem::path& path, std::uint64_t& outSize, std::string& outHex)
        {
            outSize = 0;
            outHex.clear();
            std::ifstream stream(path, std::ios::binary);
            if (!stream) { return false; }

            BCRYPT_ALG_HANDLE alg{};
            BCRYPT_HASH_HANDLE hash{};
            if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, 0) < 0) { return false; }
            struct Guard {
                BCRYPT_ALG_HANDLE& a;
                BCRYPT_HASH_HANDLE& h;
                ~Guard() {
                    if (h) { BCryptDestroyHash(h); }
                    if (a) { BCryptCloseAlgorithmProvider(a, 0); }
                }
            } guard{ alg, hash };

            DWORD hashObjectSize = 0;
            DWORD digestSize = 0;
            DWORD written = 0;
            if (BCryptGetProperty(alg, BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&hashObjectSize), sizeof(hashObjectSize), &written, 0) < 0 ||
                BCryptGetProperty(alg, BCRYPT_HASH_LENGTH, reinterpret_cast<PUCHAR>(&digestSize), sizeof(digestSize), &written, 0) < 0 ||
                digestSize != 32) {
                return false;
            }
            std::vector<UCHAR> hashObject(hashObjectSize);
            if (BCryptCreateHash(alg, &hash, hashObject.data(), hashObjectSize, nullptr, 0, 0) < 0) { return false; }

            std::array<char, 65536> buffer{};
            while (stream) {
                stream.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
                const auto got = stream.gcount();
                if (got > 0) {
                    outSize += static_cast<std::uint64_t>(got);
                    if (BCryptHashData(hash, reinterpret_cast<PUCHAR>(buffer.data()), static_cast<ULONG>(got), 0) < 0) {
                        return false;
                    }
                }
            }
            if (!stream.eof()) { return false; }

            std::array<UCHAR, 32> digest{};
            if (BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) < 0) { return false; }

            static constexpr char kHex[] = "0123456789ABCDEF";
            outHex.reserve(64);
            for (const UCHAR byte : digest) {
                outHex.push_back(kHex[byte >> 4]);
                outHex.push_back(kHex[byte & 0x0F]);
            }
            return true;
        }
    }

    // Resolves the candidate ANR DLL path without loading or executing it.
    // Checks configuredPath first (absolute, or relative to pluginDirectory);
    // otherwise checks the direct drop-in path and the extracted archive path.
    inline std::filesystem::path FindCandidateRuntime(const std::filesystem::path& configuredPath,
        const std::filesystem::path& pluginDirectory)
    {
        std::error_code ec;
        if (!configuredPath.empty()) {
            const auto candidate = configuredPath.is_absolute() ? configuredPath : (pluginDirectory / configuredPath);
            return PluginPaths::Normalize(candidate);
        }
        const auto anrDir = pluginDirectory / L"TheosRenderPipeline" / L"ANR";
        const std::array<std::filesystem::path, 2> defaults{
            anrDir / L"nvngx_dlssg.dll",
            anrDir / L"Apex Neural Rendering FG" / L"dlssg" / L"nvngx_dlssg.dll",
        };
        for (const auto& candidate : defaults) {
            if (std::filesystem::is_regular_file(candidate, ec) && !ec) {
                return PluginPaths::Normalize(candidate);
            }
            ec.clear();
        }
        return {};
    }

    // Read-only x64 PE export check for the four NGX D3D12 entry points AnrPresenter requires.
    // Never calls LoadLibrary, so menu/startup probes execute no foreign DLL code.
    inline bool HasRequiredAnrExports(const std::filesystem::path& path, std::string& outReason)
    {
        outReason.clear();
        std::ifstream file(path, std::ios::binary | std::ios::ate);
        if (!file) { outReason = "file could not be opened"; return false; }
        const auto fileEnd = file.tellg();
        if (fileEnd <= 0) { outReason = "file is empty"; return false; }
        const auto fileSize = static_cast<std::uint64_t>(fileEnd);

        const auto readAt = [&](std::uint64_t offset, void* dst, std::size_t bytes) -> bool {
            if (offset > fileSize || bytes > fileSize - offset) { return false; }
            file.seekg(static_cast<std::streamoff>(offset), std::ios::beg);
            return static_cast<bool>(file.read(static_cast<char*>(dst), static_cast<std::streamsize>(bytes)));
        };

        IMAGE_DOS_HEADER dos{};
        if (!readAt(0, &dos, sizeof(dos)) || dos.e_magic != IMAGE_DOS_SIGNATURE || dos.e_lfanew < 0) {
            outReason = "not a valid PE file";
            return false;
        }
        const auto peOffset = static_cast<std::uint64_t>(dos.e_lfanew);
        DWORD peSig{};
        IMAGE_FILE_HEADER coff{};
        if (!readAt(peOffset, &peSig, sizeof(peSig)) || peSig != IMAGE_NT_SIGNATURE ||
            !readAt(peOffset + sizeof(peSig), &coff, sizeof(coff))) {
            outReason = "missing PE header";
            return false;
        }
        if (coff.Machine != IMAGE_FILE_MACHINE_AMD64 || (coff.Characteristics & IMAGE_FILE_DLL) == 0) {
            outReason = "not an x64 DLL";
            return false;
        }
        if (coff.SizeOfOptionalHeader < sizeof(IMAGE_OPTIONAL_HEADER64) || coff.NumberOfSections == 0 ||
            coff.NumberOfSections > 128) {
            outReason = "unsupported PE optional header";
            return false;
        }
        IMAGE_OPTIONAL_HEADER64 opt{};
        const auto optOffset = peOffset + sizeof(peSig) + sizeof(coff);
        if (!readAt(optOffset, &opt, sizeof(opt)) || opt.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC) {
            outReason = "not a PE32+ image";
            return false;
        }
        if (opt.NumberOfRvaAndSizes == 0 ||
            opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress == 0 ||
            opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].Size < sizeof(IMAGE_EXPORT_DIRECTORY)) {
            outReason = "DLL has no export table";
            return false;
        }

        const auto sectionsOffset = optOffset + coff.SizeOfOptionalHeader;
        std::vector<IMAGE_SECTION_HEADER> sections(coff.NumberOfSections);
        if (!readAt(sectionsOffset, sections.data(), sections.size() * sizeof(IMAGE_SECTION_HEADER))) {
            outReason = "truncated PE section table";
            return false;
        }

        const auto rvaToOffset = [&](std::uint32_t rva, std::uint64_t needed, std::uint64_t& outOffset) -> bool {
            for (const auto& s : sections) {
                const std::uint64_t start = s.VirtualAddress;
                const std::uint64_t rawSize = s.SizeOfRawData;
                const std::uint64_t span = (std::max)(static_cast<std::uint64_t>(s.Misc.VirtualSize), rawSize);
                if (rva >= start && static_cast<std::uint64_t>(rva) - start < span) {
                    const std::uint64_t delta = static_cast<std::uint64_t>(rva) - start;
                    if (delta > rawSize || needed > rawSize - delta) { return false; }
                    outOffset = static_cast<std::uint64_t>(s.PointerToRawData) + delta;
                    return outOffset <= fileSize && needed <= fileSize - outOffset;
                }
            }
            return false;
        };

        std::uint64_t exportOffset{};
        IMAGE_EXPORT_DIRECTORY exp{};
        if (!rvaToOffset(opt.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT].VirtualAddress, sizeof(exp), exportOffset) ||
            !readAt(exportOffset, &exp, sizeof(exp))) {
            outReason = "unreadable export directory";
            return false;
        }
        if (exp.NumberOfNames == 0 || exp.NumberOfNames > 16384) {
            outReason = "no usable named exports";
            return false;
        }

        std::uint64_t namesOffset{};
        const std::uint64_t namesBytes = static_cast<std::uint64_t>(exp.NumberOfNames) * sizeof(std::uint32_t);
        if (!rvaToOffset(exp.AddressOfNames, namesBytes, namesOffset)) {
            outReason = "unreadable export name table";
            return false;
        }
        std::vector<std::uint32_t> nameRvas(exp.NumberOfNames);
        if (!readAt(namesOffset, nameRvas.data(), static_cast<std::size_t>(namesBytes))) {
            outReason = "truncated export name table";
            return false;
        }

        bool hasInit = false;
        bool hasCreate = false;
        bool hasEvaluate = false;
        bool hasRelease = false;
        std::array<char, 128> nameBuf{};
        for (const std::uint32_t nameRva : nameRvas) {
            std::uint64_t strOffset{};
            if (!rvaToOffset(nameRva, 1, strOffset)) { continue; }
            const std::size_t toRead = static_cast<std::size_t>((std::min)(
                static_cast<std::uint64_t>(nameBuf.size() - 1), fileSize - strOffset));
            if (toRead == 0 || !readAt(strOffset, nameBuf.data(), toRead)) { continue; }
            nameBuf[toRead] = '\0';
            const std::string_view name(nameBuf.data());
            if (name == "NVSDK_NGX_D3D12_Init_Ext") { hasInit = true; }
            else if (name == "NVSDK_NGX_D3D12_CreateFeature") { hasCreate = true; }
            else if (name == "NVSDK_NGX_D3D12_EvaluateFeature") { hasEvaluate = true; }
            else if (name == "NVSDK_NGX_D3D12_ReleaseFeature") { hasRelease = true; }
            if (hasInit && hasCreate && hasEvaluate && hasRelease) { return true; }
        }

        outReason = "DLL is missing required ANR NGX D3D12 exports (not an ANR runtime)";
        return false;
    }

    // Discovers and probes the ANR runtime DLL. Known builds (B19, B20) are identified
    // by exact size and SHA-256 (B19 is SDR-only; B20 supports HDR10). Newer/custom builds
    // are admitted when they pass the read-only x64 PE export check and assume HDR10 support.
    inline RuntimeProbeResult ProbeRuntime(const std::filesystem::path& configuredPath,
        const std::filesystem::path& pluginDirectory)
    {
        RuntimeProbeResult result;
        const auto candidate = FindCandidateRuntime(configuredPath, pluginDirectory);
        if (candidate.empty()) { return result; }
        std::error_code ec;
        if (!std::filesystem::is_regular_file(candidate, ec) || ec) {
            result.path = candidate;
            result.rejectionReason = "configured ANR runtime file does not exist";
            return result;
        }

        result.path = candidate;
        if (!detail::ComputeFileSha256(candidate, result.size, result.sha256)) {
            result.rejectionReason = "ANR runtime file could not be read";
            return result;
        }
        if (result.size == RuntimeB19Size && result.sha256 == RuntimeB19Hash) {
            result.build = RuntimeBuild::B19;
            result.summary = "B19 (SDR only)";
            return result;
        }
        if (result.size == RuntimeB20Size && result.sha256 == RuntimeB20Hash) {
            result.build = RuntimeBuild::B20;
            result.summary = "B20";
            return result;
        }

        std::string exportError;
        if (!HasRequiredAnrExports(candidate, exportError)) {
            result.rejectionReason = std::move(exportError);
            return result;
        }
        result.build = RuntimeBuild::Custom;
        const std::string shortHash = result.sha256.size() >= 12 ? result.sha256.substr(0, 12) : result.sha256;
        result.summary = std::format("custom ({} B, {})", result.size, shortHash);
        return result;
    }
}
