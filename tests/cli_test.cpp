#include "app.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <stdexcept>

namespace tec {
void collectCodexCli(const std::wstring&, const std::wstring&, const std::wstring&, const std::wstring&,
                     std::vector<std::wstring>&);
void collectClaudeCli(const std::wstring&, const std::wstring&, std::vector<std::wstring>&);
}

void testCliDiscovery() {
    namespace fs = std::filesystem;
    wchar_t tmp[MAX_PATH]{}, name[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, tmp) || !GetTempFileNameW(tmp, L"cli", 0, name) ||
        !DeleteFileW(name) || !CreateDirectoryW(name, nullptr))
        throw std::runtime_error("CLI test directory");
    const fs::path root(name);
    struct Cleanup {
        fs::path path;
        ~Cleanup() { std::error_code ec; fs::remove_all(path, ec); }
    } cleanup{root};
    const auto local = root / L"Local", pf = root / L"Program Files", profile = root / L"Home", roaming = root / L"Roaming";
    const auto bin = local / L"OpenAI\\Codex\\bin";
    const auto extensions = profile / L".vscode\\extensions";
    const auto npm = roaming / L"npm\\node_modules\\@openai";
    const auto vendor = L"vendor\\x86_64-pc-windows-msvc\\codex\\codex.exe";
    const std::vector<fs::path> codex{
        bin / L"codex.exe", bin / L"1234567890aBCdef\\codex.exe",
        local / L"Programs\\OpenAI\\Codex\\bin\\codex.exe", pf / L"OpenAI\\Codex\\bin\\codex.exe",
        extensions / L"openai.chatgpt-26.10.1-win32-x64\\bin\\windows-x86_64\\codex.exe",
        extensions / L"openai.chatgpt-26.10.1-win32-arm64\\bin\\windows-aarch64\\codex.exe",
        npm / L"codex" / vendor, npm / L"codex-win32-x64" / vendor,
        npm / L"codex\\node_modules\\@openai\\codex-win32-x64" / vendor
    };
    const std::vector<fs::path> claude{profile / L".local\\bin\\claude.exe",
        roaming / L"npm\\node_modules\\@anthropic-ai\\claude-code\\bin\\claude.exe"};
    const std::vector<fs::path> agy{local / L"agy\\bin\\agy.exe", pf / L"agy\\bin\\agy.exe"};
    const auto touch = [](const fs::path& file) {
        fs::create_directories(file.parent_path());
        if (!(std::ofstream(file, std::ios::binary) << "MZ")) throw std::runtime_error("CLI fixture");
    };
    for (const auto* group : {&codex, &claude, &agy})
        for (const auto& file : *group) touch(file);
    for (const auto& file : {profile / L"codex.exe", bin / L"node.exe", bin / L"project\\codex.exe",
             bin / L"1234567890abcdeg\\codex.exe", bin / L"1234567890abcdef0\\codex.exe",
             extensions / L"openai.chatgpt-1.2.3-win32-x64.fake\\bin\\windows-x86_64\\codex.exe",
             profile / L".local\\bin\\MiniBrowser.exe", local / L"agy\\bin\\powershell.exe",
             roaming / L"npm\\claude.cmd", roaming / L"npm\\node.exe"})
        touch(file);
    std::error_code linkError;
    fs::create_directory_symlink(bin / L"project", bin / L"abcdef0123456789", linkError);

    std::vector<std::wstring> found;
    auto expect = [&](const std::vector<fs::path>& files) {
        if (found.size() != files.size()) throw std::runtime_error("unexpected CLI count");
        for (const auto& file : files)
            if (std::find(found.begin(), found.end(), file.wstring()) == found.end())
                throw std::runtime_error("missing CLI path");
        found.clear();
    };
    tec::collectCodexCli(local.wstring(), pf.wstring(), profile.wstring(), roaming.wstring(), found);
    expect(codex);
    tec::collectClaudeCli(profile.wstring(), roaming.wstring(), found);
    expect(claude);
    tec::collectAntigravityApps(local.wstring(), pf.wstring(), profile.wstring(), {}, found);
    expect(agy);
}
