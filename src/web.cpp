#include "app.h"
#include <ws2tcpip.h>
#include <iphlpapi.h>
#include <shlobj.h>
#include <shellapi.h>
#include <algorithm>
#include <atomic>
#include <chrono>
#include <future>
#ifdef TEC_TESTING
#include <cstdio>
#include <stdexcept>
#endif

namespace tec {
namespace {
constexpr auto registryKey=L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{CA78C24A-7964-4F3A-8F40-DA64E9D82A11}_is1";
constexpr auto googleOption=L"TECAllowGoogleLogin";
constexpr auto servicesOption=L"TECWebServices";
unsigned enabledServices() {
    DWORD value=0, size=sizeof(value);
    if(RegGetValueW(HKEY_LOCAL_MACHINE,registryKey,servicesOption,RRF_RT_REG_DWORD,nullptr,&value,&size)!=ERROR_SUCCESS ||
       (value & ~webMask)) return 0;
    return value;
}
DWORD writeOption(const wchar_t* option, DWORD value) {
    HKEY key=nullptr;
    auto result=RegOpenKeyExW(HKEY_LOCAL_MACHINE,registryKey,0,KEY_SET_VALUE,&key);
    if(result!=ERROR_SUCCESS) return result;
    result=RegSetValueExW(key,option,0,REG_DWORD,reinterpret_cast<const BYTE*>(&value),sizeof(value));
    RegCloseKey(key); return result;
}
}
bool googleLoginAllowed() {
    DWORD value=0, size=sizeof(value);
    return RegGetValueW(HKEY_LOCAL_MACHINE,registryKey,googleOption,RRF_RT_REG_DWORD,nullptr,&value,&size)==ERROR_SUCCESS && value==1;
}
DWORD setGoogleLoginAllowed(bool enabled) {
    return writeOption(googleOption,enabled?1:0);
}
DWORD publishWebServices(unsigned apps) {
    // The unelevated launcher cannot read the administrator-only Data folder.
    return writeOption(servicesOption,apps & webMask);
}
namespace {
struct HostRule {
    unsigned services;
    const char* name;
    bool subdomains=false;
};
// Generate the Chromium routing script and validate CONNECT against the same destinations.
constexpr HostRule rules[] = {
    {githubWeb,"github.com",true}, {githubWeb,"githubassets.com",true}, {githubWeb,"githubusercontent.com",true},
    {chatgptWeb,"chatgpt.com",true}, {chatgptWeb,"oaistatic.com",true}, {chatgptWeb,"oaiusercontent.com",true},
    {chatgptWeb,"auth.openai.com",true}, {chatgptWeb,"auth0.openai.com"}, {chatgptWeb,"chat.openai.com"},
    {chatgptWeb,"api.openai.com"}, {chatgptWeb,"cdn.platform.openai.com"}, {chatgptWeb,"oaistatsig.com",true}, {chatgptWeb,"cdn.openaimerge.com"},
    {chatgptWeb,"cdn.workos.com"}, {chatgptWeb,"forwarder.workos.com"}, {chatgptWeb,"setup.workos.com"},
    {chatgptWeb,"images.workoscdn.com"}, {chatgptWeb,"frontend-apps-multi-region.workos.com"},
    {chatgptWeb | claudeWeb,"challenges.cloudflare.com"},
    {claudeWeb,"claude.ai",true}, {claudeWeb,"claudeusercontent.com",true}, {claudeWeb,"api.anthropic.com"},
    {claudeWeb,"assets-proxy.anthropic.com"}, {claudeWeb,"a-cdn.anthropic.com"}, {claudeWeb,"s-cdn.anthropic.com"},
    {claudeWeb,"platform.claude.com"}, {claudeWeb,"sso.claude.com"}, {claudeWeb,"hcaptcha.com",true},
    {claudeWeb,"claudemcpcontent.com",true},
    {geminiWeb,"gemini.google.com"}, {geminiWeb,"apis.google.com"}, {geminiWeb,"ogs.google.com"},
    {geminiWeb,"lh3.googleusercontent.com"}, {geminiWeb,"lh5.googleusercontent.com"}, {geminiWeb,"lh3.google.com"},
    {geminiWeb,"jnn-pa.googleapis.com"}, {geminiWeb,"waa-pa.clients6.google.com"}, {geminiWeb,"ogads-pa.clients6.google.com"},
    {geminiWeb,"content-push.googleapis.com"}, {geminiWeb,"www.recaptcha.net"}
};
constexpr const char* googleHosts[]={"accounts.google.com","accounts.gstatic.com","ssl.gstatic.com",
                                     "www.gstatic.com","fonts.googleapis.com","fonts.gstatic.com"};
bool validHost(const std::string& host) {
    if (host.empty() || host.size()>253 || host.front()=='.' || host.back()=='.') return false;
    size_t begin=0;
    while (begin<host.size()) {
        const size_t end=host.find('.',begin);
        const auto label=host.substr(begin,end-begin);
        if (label.empty() || label.size()>63 || label.front()=='-' || label.back()=='-' ||
            label.find_first_not_of("abcdefghijklmnopqrstuvwxyz0123456789-")!=label.npos) return false;
        if (end==host.npos) break;
        begin=end+1;
    }
    return true;
}
bool googleHostsEnabled(unsigned services,bool google) {
    return (services & geminiWeb) || ((services & optionalGoogle) && google);
}
std::string aiProxyFlags(unsigned short port) {
    // Only AI destinations use the relay. All other traffic stays subject to the ordinary WFP rules.
    std::string script="function%20FindProxyForURL(url,h){if("
        "(url.indexOf('https:')==0||url.indexOf('wss:')==0)&&url.split('/')[2]==h&&(";
    const auto add=[&](std::string name,bool subs) {
        script+="h=='"+name+"'||";
        if(subs) script+="dnsDomainIs(h,'."+name+"')||";
    };
    for(const auto& rule:rules) if(rule.services & aiWeb) add(rule.name,rule.subdomains);
    for(auto host:googleHosts) add(host,false);
    script+="false))return%20'PROXY%20127.0.0.1:"+std::to_string(port)+";%20DIRECT';return%20'DIRECT';}";
    return "--disable-quic --proxy-pac-url=data:application/x-ns-proxy-autoconfig,"+script;
}
}
bool webHostAllowed(const std::string& host,unsigned services,bool google) {
    if(!validHost(host)) return false;
    if(googleHostsEnabled(services,google))
        for(auto name:googleHosts) if(host==name) return true;
    for(const auto& rule:rules) {
        if(!(services & rule.services)) continue;
        if(host==rule.name) return true;
        if(rule.subdomains) {
            const std::string suffix=std::string(".")+rule.name;
            if(host.size()>suffix.size() && host.compare(host.size()-suffix.size(),suffix.size(),suffix)==0) return true;
        }
    }
    return false;
}
namespace {
struct Socket {
    SOCKET s;
    explicit Socket(SOCKET value):s(value){}
    ~Socket(){if(s!=INVALID_SOCKET) closesocket(s);}
    Socket(const Socket&)=delete;
};
bool sendAll(SOCKET s,const char* ptr,int len) {
    while (len>0) {
        int sent=send(s,ptr,len,0);
        if (sent<=0) return false;
        ptr+=sent; len-=sent;
    }
    return true;
}
void timeouts(SOCKET s) {
    DWORD timeout=5000;
    setsockopt(s,SOL_SOCKET,SO_RCVTIMEO,reinterpret_cast<const char*>(&timeout),sizeof(timeout));
    setsockopt(s,SOL_SOCKET,SO_SNDTIMEO,reinterpret_cast<const char*>(&timeout),sizeof(timeout));
}
void tunnel(SOCKET client,const std::atomic<bool>& stopping,const std::function<bool(const std::string&)>& allowed) {
    Socket local(client); timeouts(client);
    char buf[16384]; std::string header;
    auto end=header.npos;
    while (end==header.npos && header.size()<8192 && !stopping) {
        int n=recv(client,buf,2048,0); if(n<=0) return;
        header.append(buf,n); end=header.find("\r\n\r\n");
    }
    const auto lineEnd=header.find("\r\n");
    const auto space=header.find(' ',8);
    if (end==header.npos || lineEnd==header.npos || space==header.npos || space>=lineEnd || header.compare(0,8,"CONNECT ")!=0) return;
    auto authority=header.substr(8,space-8);
    for(auto& c:authority) if(c>='A' && c<='Z') c+=32;
    const auto host=authority.size()>4 && authority.compare(authority.size()-4,4,":443")==0
        ? authority.substr(0,authority.size()-4) : std::string();
    if(!allowed(host)) {
        static const char denied[]="HTTP/1.1 403 Forbidden\r\nConnection: close\r\nContent-Length: 0\r\n\r\n";
        sendAll(client,denied,sizeof(denied)-1); return;
    }
    addrinfo hints{},*addresses=nullptr; hints.ai_socktype=SOCK_STREAM; hints.ai_protocol=IPPROTO_TCP;
    if (getaddrinfo(host.c_str(),"443",&hints,&addresses)!=0) return;
    SOCKET upstream=INVALID_SOCKET;
    for(auto a=addresses;a && !stopping;a=a->ai_next) {
        SOCKET s=socket(a->ai_family,SOCK_STREAM,IPPROTO_TCP); if(s==INVALID_SOCKET) continue;
        u_long nonblocking=1;
        if(ioctlsocket(s,FIONBIO,&nonblocking)==0) {
            int rc=connect(s,a->ai_addr,static_cast<int>(a->ai_addrlen));
            if(rc==SOCKET_ERROR && WSAGetLastError()==WSAEWOULDBLOCK) {
                fd_set writes,errors; FD_ZERO(&writes); FD_SET(s,&writes); FD_ZERO(&errors); FD_SET(s,&errors);
                timeval tv{4,0}; int err=0,size=sizeof(err);
                rc=(select(0,nullptr,&writes,&errors,&tv)>0 && FD_ISSET(s,&writes) &&
                    getsockopt(s,SOL_SOCKET,SO_ERROR,reinterpret_cast<char*>(&err),&size)==0 && !err)?0:-1;
            }
            nonblocking=0;
            if(rc==0 && ioctlsocket(s,FIONBIO,&nonblocking)==0) {upstream=s;break;}
        }
        closesocket(s);
    }
    freeaddrinfo(addresses); Socket remote(upstream);
    if(upstream==INVALID_SOCKET || !allowed(host)) return;
    timeouts(upstream);
    static const char ready[]="HTTP/1.1 200 Connection Established\r\n\r\n";
    if (!sendAll(client,ready,sizeof(ready)-1) || !sendAll(upstream,header.data()+end+4,static_cast<int>(header.size()-end-4))) return;
    while(!stopping) {
        fd_set fds; FD_ZERO(&fds); FD_SET(client,&fds); FD_SET(upstream,&fds); timeval tv{1,0};
        int n=select(0,&fds,nullptr,nullptr,&tv); if(n<0 || !allowed(host)) return;
        for(auto from : {client,upstream}) if(FD_ISSET(from,&fds)) {
            int received=recv(from,buf,sizeof(buf),0);
            if(received<=0 || !sendAll(from==client ? upstream : client,buf,received)) return;
        }
    }
}
std::wstring miniBrowserExe() {
    wchar_t command[32768]{};
    DWORD bytes=sizeof(command);
    if(RegGetValueW(HKEY_CURRENT_USER,L"Software\\Classes\\MiniBrowser.URL\\shell\\open\\command",
                    nullptr,RRF_RT_REG_SZ,nullptr,command,&bytes)!=ERROR_SUCCESS) return {};
    int argc=0; LPWSTR* argv=CommandLineToArgvW(command,&argc);
    if(!argv) return {};
    std::wstring exe=argc ? argv[0] : L"";
    LocalFree(argv);
    const auto slash=exe.rfind(L'\\');
    if(exe.size()<4 || exe[1]!=L':' || exe[2]!=L'\\' || slash==exe.npos ||
       _wcsicmp(exe.c_str()+slash+1,L"MiniBrowser.exe")!=0) return {};
    const auto attr=GetFileAttributesW(exe.c_str());
    return attr!=INVALID_FILE_ATTRIBUTES && !(attr&FILE_ATTRIBUTE_DIRECTORY) ? exe : L"";
}
// Only accept loopback requests from the MiniBrowser process paired with this relay.
bool browserClient(SOCKET client, DWORD pid) {
    sockaddr_in peer{},local{};
    int len=sizeof(peer);
    if(getpeername(client,reinterpret_cast<sockaddr*>(&peer),&len) ||
       getsockname(client,reinterpret_cast<sockaddr*>(&local),&len)) return false;
    DWORD size=0;
    std::vector<BYTE> bytes;
    for(int i=0;i<3;++i) {
        DWORD rc=GetExtendedTcpTable(bytes.data(),&size,FALSE,AF_INET,TCP_TABLE_OWNER_PID_CONNECTIONS,0);
        if(rc==ERROR_INSUFFICIENT_BUFFER) {bytes.resize(size); continue;}
        if(rc!=NO_ERROR || bytes.empty()) return false;
        auto table=reinterpret_cast<MIB_TCPTABLE_OWNER_PID*>(bytes.data());
        for(DWORD n=0;n<table->dwNumEntries;++n) {
            const auto& row=table->table[n];
            if(row.dwLocalAddr==peer.sin_addr.s_addr && row.dwLocalPort==peer.sin_port &&
               row.dwRemoteAddr==local.sin_addr.s_addr && row.dwRemotePort==local.sin_port &&
               row.dwState==MIB_TCP_STATE_ESTAB && row.dwOwningPid==pid) return true;
        }
        break;
    }
    return false;
}
struct Handle {
    HANDLE h=nullptr;
    ~Handle(){if(h) CloseHandle(h);}
};
bool webBlocking() {
    Handle marker{OpenEventW(SYNCHRONIZE,FALSE,webBlockEvent)};
    return marker.h || GetLastError()!=ERROR_FILE_NOT_FOUND;
}
bool relayHostAllowed(const std::string& host,bool github,unsigned selected,bool google) {
    // Qt caches the PAC. Recheck both new and existing tunnels against the current settings.
    if(!github && !webBlocking()) return webHostAllowed(host,aiWeb,true);
    return webHostAllowed(host,selected & (github ? githubWeb : aiWeb),google);
}
bool profileInUse(const std::wstring& root) {
    auto lock=root+L"\\MiniBrowser\\instance.lock";
    HANDLE file=CreateFileW(lock.c_str(),GENERIC_READ,0,nullptr,OPEN_EXISTING,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE) return GetLastError()==ERROR_SHARING_VIOLATION;
    CloseHandle(file);
    return false;
}
bool browserParent(HANDLE channel,const std::wstring& browser,PROCESS_INFORMATION& proc) {
    if(GetFileType(channel)!=FILE_TYPE_PIPE || !GetNamedPipeServerProcessId(channel,&proc.dwProcessId)) return false;
    proc.hProcess=OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,proc.dwProcessId);
    wchar_t path[32768]{};
    DWORD length=32768;
    return proc.hProcess && QueryFullProcessImageNameW(proc.hProcess,0,path,&length) &&
           _wcsicmp(path,browser.c_str())==0;
}
}
int webWindow(const WebService* service) {
    // A regular MiniBrowser starts its own relay before Qt WebEngine first reads the proxy flags.
    const bool automatic=!service;
    const bool github=service && service->bit==githubWeb;
    auto fail=[automatic](const wchar_t* text){
        if(!automatic) MessageBoxW(nullptr,text,L"MiniBrowser 웹 연결",MB_OK|MB_ICONINFORMATION);
        return 1;
    };
    if(IsUserAnAdmin()) return fail(L"시작 메뉴의 웹 바로가기를 일반 사용자로 여세요.");
    if(service && !(enabledServices() & service->bit)) return fail(L"외부 연결 제어 설정에서 해당 웹 서비스를 체크하고 저장하세요.");
    const auto browser=miniBrowserExe();
    if(browser.empty()) return fail(L"현재 사용자에게 등록된 MiniBrowser를 찾을 수 없습니다. MiniBrowser 0.4.0 이상을 설치하세요.");
    const auto channel=GetStdHandle(STD_OUTPUT_HANDLE);
    PROCESS_INFORMATION proc{};
    struct Process {PROCESS_INFORMATION& p;~Process(){if(p.hProcess) CloseHandle(p.hProcess);}} process{proc};
    if(automatic && !browserParent(channel,browser,proc)) return 1;
    Handle mutex{CreateMutexW(nullptr,FALSE,github ? L"Local\\TEC.GitHubBrowser" : L"Local\\TEC.AiBrowser")};
    bool running=GetLastError()==ERROR_ALREADY_EXISTS;
    if(!mutex.h) return fail(L"MiniBrowser 실행 상태를 확인할 수 없습니다.");
    if(running && automatic) return 1;
    if(running && github) return fail(L"이미 열린 GitHub 전용 창을 사용하세요.");
    std::wstring profile;
    if(!automatic) {
        PWSTR local=nullptr; if(FAILED(SHGetKnownFolderPath(FOLDERID_LocalAppData,0,nullptr,&local))) return 1;
        profile=local; CoTaskMemFree(local);
        // Older browsers already holding the normal profile cannot accept a new PAC.
        if(github || (!running && profileInUse(profile))) {
            if(!github) {
                CloseHandle(mutex.h);
                mutex.h=CreateMutexW(nullptr,FALSE,L"Local\\TEC.AiMiniBrowser");
                running=GetLastError()==ERROR_ALREADY_EXISTS;
                if(!mutex.h) return fail(L"MiniBrowser 전용 창의 실행 상태를 확인할 수 없습니다.");
            }
            profile+=github ? L"\\Toggle External Connection\\GitHubMiniBrowser" : L"\\Toggle External Connection\\AiMiniBrowser";
            if(!SetEnvironmentVariableW(L"LOCALAPPDATA",profile.c_str())) return fail(L"전용 프로필을 설정할 수 없습니다.");
        }
    }
    auto launch=[&] {
        const auto workingDir=browser.substr(0,browser.rfind(L'\\'));
        std::wstring cmd=L"\""+browser+L"\" --open-url "+service->url;
        STARTUPINFOW startup{sizeof(startup)};
        if(!CreateProcessW(browser.c_str(),&cmd[0],nullptr,nullptr,FALSE,0,nullptr,workingDir.c_str(),&startup,&proc)) return false;
        CloseHandle(proc.hThread);
        return true;
    };
    if(running) return launch() ? 0 : fail(L"MiniBrowser에서 새 탭을 열 수 없습니다.");
    WSADATA data{}; if(WSAStartup(MAKEWORD(2,2),&data)!=0) return 1;
    struct Winsock {~Winsock(){WSACleanup();}} winsock;
    Socket listener(socket(AF_INET,SOCK_STREAM,IPPROTO_TCP));
    sockaddr_in address{}; address.sin_family=AF_INET; address.sin_addr.s_addr=htonl(INADDR_LOOPBACK);
    BOOL exclusive=TRUE; int len=sizeof(address);
    if(listener.s==INVALID_SOCKET || setsockopt(listener.s,SOL_SOCKET,SO_EXCLUSIVEADDRUSE,reinterpret_cast<const char*>(&exclusive),sizeof(exclusive))!=0 ||
       bind(listener.s,reinterpret_cast<sockaddr*>(&address),len)!=0 || listen(listener.s,SOMAXCONN)!=0 ||
       getsockname(listener.s,reinterpret_cast<sockaddr*>(&address),&len)!=0) return fail(L"MiniBrowser 중계 연결을 열 수 없습니다.");
    const auto port=ntohs(address.sin_port);
    auto flags=github ?
        "--disable-quic --proxy-bypass-list=<-loopback> --proxy-server=http://127.0.0.1:"+std::to_string(port) :
        aiProxyFlags(port);
    if(automatic) {
        flags+='\n';
        DWORD written=0;
        if(!WriteFile(channel,flags.data(),static_cast<DWORD>(flags.size()),&written,nullptr) || written!=flags.size()) return 1;
    } else if(!SetEnvironmentVariableA("QTWEBENGINE_CHROMIUM_FLAGS",flags.c_str()) || !launch()) {
        return fail(L"MiniBrowser 웹 중계를 시작할 수 없습니다.");
    }
    const auto allowed=[github](const std::string& host) {
        return relayHostAllowed(host,github,enabledServices(),googleLoginAllowed());
    };
    std::atomic<bool> stopping{false};
    bool connected=false;
    std::vector<std::future<void>> workers;
    workers.reserve(64);
    while(WaitForSingleObject(proc.hProcess,0)==WAIT_TIMEOUT) {
        workers.erase(std::remove_if(workers.begin(),workers.end(),[](auto& w){return w.wait_for(std::chrono::seconds(0))==std::future_status::ready;}),workers.end());
        fd_set incoming; FD_ZERO(&incoming); FD_SET(listener.s,&incoming); timeval tv{0,200000};
        if(select(0,&incoming,nullptr,nullptr,&tv)<=0) continue;
        SOCKET client=accept(listener.s,nullptr,nullptr); if(client==INVALID_SOCKET) continue;
        if(workers.size()>=64 || !browserClient(client,proc.dwProcessId)) {closesocket(client);continue;}
        connected=true;
        try {workers.push_back(std::async(std::launch::async,tunnel,client,std::cref(stopping),allowed));}
        catch(...) {closesocket(client);}
    }
    DWORD exitCode=0; GetExitCodeProcess(proc.hProcess,&exitCode);
    stopping=true;
    if(!automatic && !connected && (exitCode!=0 || profileInUse(profile)))
        return fail(github ? L"기존 GitHub 전용 창을 닫은 뒤 다시 여세요." :
                               L"실행 중인 MiniBrowser에는 새 설정을 적용할 수 없습니다. 작업을 저장하고 창을 모두 닫은 뒤 트레이에서 다시 여세요.");
    return 0;
}

#ifdef TEC_TESTING
void testBrowserRelay(const std::wstring& root) {
    const auto flags=aiProxyFlags(43210);
    if(flags.size()>=8192 || flags.find("PROXY%20127.0.0.1:43210")==flags.npos ||
       flags.find("github.com")!=flags.npos) throw std::runtime_error("invalid local AI relay");
    for(const auto& rule:rules) if(rule.services & aiWeb) {
        if(flags.find("h=='"+std::string(rule.name)+"'")==flags.npos)
            throw std::runtime_error("missing AI route");
    }

    wchar_t self[32768]{};
    Handle read,write;
    PROCESS_INFORMATION proc{};
    if(!GetModuleFileNameW(nullptr,self,32768) || !CreatePipe(&read.h,&write.h,nullptr,0) ||
       !browserParent(write.h,self,proc) || proc.dwProcessId!=GetCurrentProcessId())
        throw std::runtime_error("browser pipe identity");
    CloseHandle(proc.hProcess);
    if(browserParent(write.h,L"other.exe",proc)) throw std::runtime_error("wrong pipe owner accepted");
    CloseHandle(proc.hProcess);

    const auto profile=root+L"\\MiniBrowser", lock=profile+L"\\instance.lock";
    if(!CreateDirectoryW(profile.c_str(),nullptr) || profileInUse(root)) throw std::runtime_error("fresh profile marked busy");
    {
        Handle file{CreateFileW(lock.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr)};
        if(file.h==INVALID_HANDLE_VALUE || !profileInUse(root)) throw std::runtime_error("active profile missed");
    }
    if(profileInUse(root) || !DeleteFileW(lock.c_str()) || !RemoveDirectoryW(profile.c_str()))
        throw std::runtime_error("stale lock marked busy");
}
void testRelayPolicy(bool blocked) {
    if(webBlocking()!=blocked || !relayHostAllowed("claude.ai",false,claudeWeb,false) ||
       relayHostAllowed("chatgpt.com",false,claudeWeb,false)==blocked ||
       !relayHostAllowed("chatgpt.com",false,chatgptWeb,false) ||
       relayHostAllowed("claude.ai",false,0,true)==blocked ||
       relayHostAllowed("accounts.google.com",false,claudeWeb,false)==blocked ||
       !relayHostAllowed("accounts.google.com",false,geminiWeb,false) ||
       relayHostAllowed("example.com",false,webMask,true) || relayHostAllowed("github.com",false,webMask,true) ||
       relayHostAllowed("claude.ai",true,webMask,true) || relayHostAllowed("github.com",true,0,false))
        throw std::runtime_error("web selection or block lifetime");
}
void testCiWebProxy() {
    wchar_t ci[16]{},system[MAX_PATH]{};
    if(!GetEnvironmentVariableW(L"GITHUB_ACTIONS",ci,16) || wcscmp(ci,L"true") || !GetSystemDirectoryW(system,MAX_PATH))
        throw std::runtime_error("CI only");
    WSADATA ws{}; if(WSAStartup(MAKEWORD(2,2),&ws)) throw std::runtime_error("WSAStartup");
    struct Cleanup {~Cleanup(){WSACleanup();}} cleanup;
    Socket listener(socket(AF_INET,SOCK_STREAM,IPPROTO_TCP));
    sockaddr_in addr{};addr.sin_family=AF_INET;addr.sin_addr.s_addr=htonl(INADDR_LOOPBACK);int len=sizeof(addr);
    if(bind(listener.s,reinterpret_cast<sockaddr*>(&addr),len) || listen(listener.s,4) ||
       getsockname(listener.s,reinterpret_cast<sockaddr*>(&addr),&len)) throw std::runtime_error("proxy test listener");
    struct Probe {const wchar_t* url; bool google,allowed; unsigned services=githubWeb;};
    for(const auto& probe : {Probe{L"https://api.github.com/repos/git/git",false,true},
                             Probe{L"https://accounts.google.com/.well-known/openid-configuration",false,false},
                             Probe{L"https://accounts.google.com/.well-known/openid-configuration",true,true},
                             Probe{L"https://accounts.google.com/ServiceLogin?hl=ko",true,true},
                             Probe{L"https://www.google.com/",true,false},Probe{L"https://mail.google.com/",true,false},
                             Probe{L"https://example.com/",true,false},
                             Probe{L"https://chatgpt.com/",false,true,chatgptWeb},
                             Probe{L"https://claude.ai/",false,true,claudeWeb},
                             Probe{L"https://gemini.google.com/app",false,true,geminiWeb},
                             Probe{L"https://github.com/",true,false,aiWeb},
                             Probe{L"https://claude.ai/",false,false,chatgptWeb},
                             Probe{L"https://www.google.com/",true,false,aiWeb}}) {
        std::atomic<bool> stopping{false};
        std::wstring curl=std::wstring(system)+L"\\curl.exe";
        std::wstring command=L"\""+curl+L"\" --disable --noproxy \"\" --silent "+
            (probe.services==githubWeb ? L"--fail " : L"")+L"--max-time 15 --output NUL --proxy http://127.0.0.1:"+
            std::to_wstring(ntohs(addr.sin_port))+L" "+probe.url;
        STARTUPINFOW si{sizeof(si)}; PROCESS_INFORMATION proc{};
        if(!CreateProcessW(curl.c_str(),&command[0],nullptr,nullptr,FALSE,CREATE_NO_WINDOW,nullptr,nullptr,&si,&proc))
            throw std::runtime_error("curl unavailable");
        auto serve=std::async(std::launch::async,[&] {
            fd_set f;FD_ZERO(&f);FD_SET(listener.s,&f);timeval tv{12,0};
            if(select(0,&f,nullptr,nullptr,&tv)<=0) throw std::runtime_error("curl did not reach proxy");
            SOCKET client=accept(listener.s,nullptr,nullptr);
            if(!browserClient(client,proc.dwProcessId) || browserClient(client,GetCurrentProcessId())) {
                closesocket(client);
                throw std::runtime_error("proxy socket ownership mismatch");
            }
            tunnel(client,stopping,[&](const std::string& host) {
                const bool allow=webHostAllowed(host,probe.services,probe.google);
                if(allow!=probe.allowed) throw std::runtime_error("wrong service selected by relay");
                return allow;
            });
        });
        WaitForSingleObject(proc.hProcess,20000);DWORD code=0;GetExitCodeProcess(proc.hProcess,&code);
        CloseHandle(proc.hThread);CloseHandle(proc.hProcess);stopping=true;serve.get();
        if ((code==0)!=probe.allowed) {
            std::fprintf(stderr,"Relay probe failed for %ls\n",probe.url);
            throw std::runtime_error("web relay mismatch, curl="+std::to_string(code));
        }
    }
}
#endif
}
