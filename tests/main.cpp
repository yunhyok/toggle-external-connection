#include "app.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <ws2tcpip.h>

void testHistory();
void testCliDiscovery();
void testEngine();
void testWfpRollback();
void testWfpProbe();
void testCiAppException();
namespace tec { void testCiWebProxy(); void testBrowserRelay(const std::wstring& root); }

static void check(bool condition, const char* description) {
    if (!condition) throw std::runtime_error(description);
}

static void testSettings() {
    int family = 0; unsigned bits = 0; std::array<unsigned char,16> bytes{};
    check(tec::parsePrefix(L"192.0.2.128/25",family,bytes,bits) && family == AF_INET &&
          bits == 25 && bytes[3] == 128, "IPv4 subnet");
    check(tec::parsePrefix(L"2001:db8:abcd::/48",family,bytes,bits) && family == AF_INET6 &&
          bytes[4] == 0xab && bits == 48, "IPv6 subnet");
    check(tec::parsePrefix(L"2001:db8::4",family,bytes,bits) && bits == 128, "IPv6 host");
    for (auto s : {L"192.0.2.3/24", L"999.0.0.1", L"2001:db8::/129", L"1.2.3.4/1x",
                  L"192.0.2.1/32/1", L"hostname", L""})
        check(!tec::parsePrefix(s,family,bytes,bits), "malformed or host-bit prefix");
    tec::Settings config{L"{FE379A83-E678-405B-8581-6E2E7CAAA280}",{L"192.0.2.0/24"},{L"2001:db8::53"}};
    std::wstring error;
    check(tec::validate(config,error), "valid settings");
    std::vector<std::wstring> expanded;
    check(tec::expandNetworks({L"172.16.1.*",L"172.17.*.*",L"172.18.1.2?"},expanded,error) &&
          expanded==std::vector<std::wstring>{L"172.16.1.0/24",L"172.17.0.0/16",L"172.18.1.20/30",L"172.18.1.24/30",L"172.18.1.28/31"},"exact wildcard ranges");
    for (auto bad : {L"*.*.*.*",L"172.1.*",L"172.3?.999.*",L"10.*.*.1",L"a.b.*.1",L"10.0.?.*/24"})
        check(!tec::expandNetworks({bad},expanded,error),"overbroad, excessive or malformed wildcard");
    using namespace tec;
    for(auto host : {"github.com","api.github.com","github.githubassets.com","release-assets.githubusercontent.com"})
        check(webHostAllowed(host,githubWeb,false),"GitHub host");
    for(auto host : {"notgithub.com","github.com.evil.test","127.0.0.1","user@github.com","xx..github.com","gitlab.com"})
        check(!webHostAllowed(host,githubWeb,false),"off-site relay refused");
    for(auto host : {"accounts.google.com","www.gstatic.com","ssl.gstatic.com","fonts.gstatic.com"})
        check(webHostAllowed(host,githubWeb,true) && !webHostAllowed(host,githubWeb,false),"Google identity needs separate opt-in");
    for(auto host : {"accounts.google.com.attacker.test","fake.accounts.google.com","google.com",
                     "mail.google.com","drive.google.com","foo.googleapis.com","accounts.google.com:80"})
        check(!webHostAllowed(host,githubWeb,true),"exact Google authentication hosts only");
    struct Site {const char* host; unsigned mask;};
    for (const auto& site : {Site{"github.com",githubWeb}, Site{"chatgpt.com",chatgptWeb},
         Site{"ws.chatgpt.com",chatgptWeb}, Site{"auth.openai.com",chatgptWeb},
         Site{"cdn.oaistatic.com",chatgptWeb}, Site{"files.oaiusercontent.com",chatgptWeb},
         Site{"claude.ai",claudeWeb}, Site{"api.anthropic.com",claudeWeb},
         Site{"assets-proxy.anthropic.com",claudeWeb}, Site{"newassets.hcaptcha.com",claudeWeb},
         Site{"waa-pa.clients6.google.com",geminiWeb},
         Site{"gemini.google.com",geminiWeb}, Site{"accounts.google.com",geminiWeb},
         Site{"challenges.cloudflare.com",chatgptWeb|claudeWeb}}) {
        for (unsigned mask=0; mask<256; ++mask)
            check(webHostAllowed(site.host,mask,false)==bool(site.mask & mask),"independent web permissions");
    }
    for (auto host : {"chatgpt.com.evil.test","notchatgpt.com","user@claude.ai","xx..claude.ai",
         "claude.ai:80","-bad.chatgpt.com","gemini.google.com.","foo.gemini.google.com","google.com",
         "www.google.com","drive.google.com","mail.google.com","foo.googleapis.com","127.0.0.1",
         "example.com","www.openai.com","claude.com","bing.com","evilgithub.com"})
        check(!webHostAllowed(host,webMask,true),"unrelated or malformed host");
    check(webHostAllowed("accounts.google.com",chatgptWeb,true) &&
          !webHostAllowed("accounts.google.com",0,true),"Google login requires selected web service");
    std::vector<std::wstring> paths;
    check(resolveApps(webMask,paths,error) && paths.empty(),"web-only selections have no blanket app permit");
    auto invalid = config; invalid.networks = {L"::/0"};
    check(!tec::validate(invalid,error), "default allow-all route");
    invalid = config; invalid.dns = {L"192.0.2.0/24"};
    check(!tec::validate(invalid,error), "DNS must be a single endpoint");
    wchar_t tmp[MAX_PATH]{}, path[MAX_PATH]{};
    check(GetTempPathW(MAX_PATH,tmp) && GetTempFileNameW(tmp,L"tec",0,path), "temporary path");
    check(DeleteFileW(path) && CreateDirectoryW(path,nullptr), "temporary directory");
    const std::wstring dir(path);
    testBrowserRelay(dir);
    check(!tec::trustedInstallPath(dir,false,error), "user-controlled directory cannot host an elevated app");
    for (const auto invalidPath : {L"D:\\",L"relative\\app.exe",L"\\\\server\\share\\app.exe",L"D:\\Apps\\..\\app.exe",L"D:\\Apps\\trailing.\\app.exe"})
        check(!tec::trustedInstallPath(invalidPath,true,error), "unsafe installation path rejected");
    check(tec::saveSettings(dir,config,error), "write configuration");
    tec::Settings loaded;
    check(tec::loadSettings(dir,loaded,error) && !loaded.apps,"legacy settings default exceptions off");
    config.apps=25; config.networks={L"172.16.*.*"};
    check(tec::saveSettings(dir,config,error),"write opt-in exceptions");
    check(!tec::saveSettings(dir,invalid,error) && tec::loadSettings(dir,loaded,error) &&
          loaded.networks == config.networks && loaded.dns == config.dns && loaded.guid == config.guid && loaded.apps==25,
          "invalid replacement preserves last confirmed settings");
    config.apps=255;
    check(saveSettings(dir,config,error) && loadSettings(dir,loaded,error) && loaded.apps==255,
          "save and reload all AI web selections");
    config.apps=256;
    check(!validate(config,error),"unknown service bit rejected");
    DeleteFileW((dir+L"\\settings.dat").c_str()); RemoveDirectoryW(path);
}

static void testAntigravityDiscovery() {
    wchar_t tmp[MAX_PATH]{}, rootBuf[MAX_PATH]{};
    check(GetTempPathW(MAX_PATH, tmp) && GetTempFileNameW(tmp, L"agy", 0, rootBuf), "antigravity temp path");
    DeleteFileW(rootBuf);
    const std::filesystem::path root(rootBuf);
    struct Cleanup {
        std::filesystem::path p;
        ~Cleanup() { std::error_code ec; std::filesystem::remove_all(p, ec); }
    } cleanup{root};
    const auto touch = [](const std::filesystem::path& file) {
        std::filesystem::create_directories(file.parent_path());
        std::ofstream out(file, std::ios::binary);
        out << "MZ";
    };
    const auto local = root / L"LocalAppData";
    const auto pf = root / L"ProgramFiles";
    const auto profile = root / L"Profile";
    const auto custom = root / L"CustomAntigravity";
    const std::vector<std::filesystem::path> expected = {
        local / L"Programs" / L"Antigravity" / L"Antigravity.exe",
        local / L"Programs" / L"Antigravity" / L"resources" / L"bin" / L"language_server.exe",
        local / L"Programs" / L"Antigravity IDE" / L"Antigravity IDE.exe",
        local / L"Programs" / L"Antigravity IDE" / L"resources" / L"app" / L"extensions" / L"antigravity" / L"bin" / L"language_server_windows_x64.exe",
        local / L"agy" / L"bin" / L"agy.exe",
        pf / L"Antigravity" / L"Antigravity.exe",
        custom / L"Antigravity.exe",
        custom / L"resources" / L"bin" / L"language_server_windows_arm64.exe",
        profile / L".local" / L"bin" / L"agy.exe",
        profile / L".gemini" / L"antigravity" / L"plugin_data" / L"gdrive" / L"bin" / L"gdrive-1.exe"
    };
    for (const auto& f : expected) touch(f);
    touch(profile / L".gemini" / L"antigravity" / L"plugin_data" / L"gdrive" / L"bin" / L"readme.txt");
    std::vector<std::wstring> found;
    tec::collectAntigravityApps(local.wstring(), pf.wstring(), profile.wstring(),
        {custom.wstring() + L"\\", (local / L"Programs" / L"antigravity").wstring() + L"\\"}, found);
    check(found.size() == expected.size(), "exact deduplicated Antigravity binary count");
    for (const auto& file : expected) {
        const auto target = file.wstring();
        const bool present = std::any_of(found.begin(), found.end(), [&](const std::wstring& p) {
            return _wcsicmp(p.c_str(), target.c_str()) == 0;
        });
        check(present, "discovered expected Antigravity executable");
    }
}

int main(int argc, char** argv) {
    try {
        if (argc==2 && std::strcmp(argv[1],"--ci-app-exception")==0) {
            testCiAppException(); tec::testCiWebProxy();
            std::puts("PASS: selected app only, direct recovery, MiniBrowser HTTPS relay and unrelated hosts refused."); return 0;
        }
        if (argc==2 && std::strcmp(argv[1],"--inspect-apps")==0) {
            for(unsigned i=0;i<4;++i) {
                std::vector<std::wstring> paths; std::wstring error;
                if(!tec::resolveApps(1u<<i,paths,error)) {std::puts("not installed");continue;}
                for(const auto& p:paths) std::wprintf(L"%ls\n",p.c_str());
            }
            return 0;
        }
        if (argc == 2 && std::strcmp(argv[1], "--ci-wfp-rollback") == 0) {
            testWfpRollback();
            std::puts("PASS: Windows accepted staged WFP rules; transaction aborted.");
            return 0;
        }
        if (argc == 2 && std::strcmp(argv[1], "--ci-wfp-probe") == 0) {
            testWfpProbe();
            std::puts("PASS: test process TCP and UDP denial events matched the destination and application.");
            return 0;
        }
        if (argc == 2 && std::strcmp(argv[1], "--ci-install-path") == 0) {
            // Installer smoke tests only: no engine or network policy is opened.
            std::wstring error;
            const auto exe=tec::installedExe();
            check(!exe.empty() && tec::trustedInstallPath(exe,true,error), "registered executable is protected");
            const auto dir=tec::storageDir(error);
            check(dir==exe.substr(0,exe.find_last_of(L'\\'))+L"\\Data", "storage follows registered installation");
            tec::Settings config{L"{FE379A83-E678-405B-8581-6E2E7CAAA280}",{L"192.0.2.0/24"},{}};
            check(tec::saveSettings(dir,config,error), "settings in selected directory");
            tec::Settings loaded;
            check(tec::loadSettings(dir,loaded,error) && loaded.guid==config.guid, "reload selected-directory settings");
            std::puts("PASS: protected registered executable and installation-local settings.");
            return 0;
        }
        if (argc != 1) return 2;
        testSettings(); testAntigravityDiscovery(); testCliDiscovery(); testEngine(); testHistory();
        std::puts("PASS: settings, filter/attribution policy, history and retention (offline).");
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr,"FAIL: %s\n",ex.what()); return 1;
    }
}
