#include "platform/windows/denidesk_update_stage.h"
#include <windows.h>
#include <shellapi.h>
#include <filesystem>
#include <string>
#include <string_view>
#include <stdexcept>
#include <vector>
#include <cstdint>
#include <limits>

namespace {
namespace fs=std::filesystem;
using namespace lume::platform::windows::denidesk;
struct Handle{HANDLE value=nullptr;~Handle(){if(value)CloseHandle(value);}};
bool Russian(){return PRIMARYLANGID(GetUserDefaultUILanguage())==LANG_RUSSIAN;}
const wchar_t* T(const wchar_t* ru,const wchar_t* en){return Russian()?ru:en;}
void Notice(const std::wstring& message,UINT icon=MB_ICONINFORMATION) {
    MessageBoxW(nullptr,message.c_str(),L"DeniDesk",MB_OK|icon|MB_SETFOREGROUND);
}
void Check(bool ok){if(!ok)throw std::runtime_error("update-path");}
std::string Ascii(std::wstring_view input) {
    std::string result;for(const auto ch:input){Check(ch>=32&&ch<127);result+=static_cast<char>(ch);}return result;
}
std::uint64_t Number(std::wstring_view input) {
    Check(!input.empty()&&input.size()<=20);
    std::uint64_t result=0;
    for(const auto ch:input){Check(ch>=L'0'&&ch<=L'9');
        const auto digit=static_cast<unsigned>(ch-L'0');
        Check(result<=(std::numeric_limits<std::uint64_t>::max()-digit)/10);result=result*10+digit;}
    return result;
}
std::wstring SafeError(std::string_view input) {
    if(input.size()>80)return L"update-error";
    std::wstring result;
    for(const auto c:input){if(!((c>='a'&&c<='z')||c=='-'))return L"update-error";result+=static_cast<wchar_t>(c);}
    return result;
}
bool ParentMatches(HANDLE parent,const fs::path& expected) {
    std::vector<wchar_t> path(32768);DWORD size=static_cast<DWORD>(path.size());
    if(!QueryFullProcessImageNameW(parent,0,path.data(),&size))return false;
    return CompareStringOrdinal(path.data(),static_cast<int>(size),expected.c_str(),-1,TRUE)==CSTR_EQUAL;
}
bool StartShell(const fs::path& installed) {
    const auto executable=installed/L"LumeShell.exe";
    auto command=L"\""+executable.wstring()+L"\"";
    STARTUPINFOW startup{};startup.cb=sizeof(startup);
    PROCESS_INFORMATION process{};
    if(!CreateProcessW(executable.c_str(),command.data(),nullptr,nullptr,FALSE,0,nullptr,installed.c_str(),&startup,&process))
        return false;
    CloseHandle(process.hThread);Handle running{process.hProcess};
    // A quick process exit is not a successful restart. A running process is
    // not proof of full UI health, so retain the rollback folder in all cases.
    return WaitForSingleObject(running.value,10000)==WAIT_TIMEOUT;
}
}
int WINAPI wWinMain(HINSTANCE,HINSTANCE,PWSTR,int) {
    int argc=0;LPWSTR* argv=CommandLineToArgvW(GetCommandLineW(),&argc);
    struct Args{LPWSTR* value;~Args(){if(value)LocalFree(value);}} args{argv};
    try {
        Check(argv&&argc==9&&std::wstring_view(argv[1])==L"--apply");
        const auto installed=fs::path(argv[2]),archive=fs::path(argv[3]);
        Check(installed.is_absolute()&&archive.is_absolute()&&!installed.filename().empty()&&
              archive.filename()==L"DeniDeskUpdate.zip");
        const auto pid=Number(argv[8]);Check(pid>0&&pid<=MAXDWORD&&pid!=GetCurrentProcessId());
        Handle parent{OpenProcess(SYNCHRONIZE|PROCESS_QUERY_LIMITED_INFORMATION,FALSE,static_cast<DWORD>(pid))};
        Check(parent.value&&ParentMatches(parent.value,installed/L"LumeShell.exe"));
        const UpdatePackage package{archive,installed,Ascii(argv[4]),Ascii(argv[5]),Ascii(argv[6]),Number(argv[7])};
        const auto stage=Stage(package);
        if(!stage.error.empty()){
            Notice(std::wstring(T(L"Обновление не прошло проверку. Текущая установка не изменена: ",
                L"The update did not pass verification. The existing installation was not changed: "))+SafeError(stage.error),MB_ICONERROR);
            return 2;
        }
        if(WaitForSingleObject(parent.value,0)!=WAIT_OBJECT_0){
            const auto response=MessageBoxW(nullptr,T(
                L"Обновление проверено. Полностью закрой DeniDesk через значок в трее и нажми OK. Настройки и предыдущая версия будут сохранены.",
                L"The update is verified. Exit DeniDesk from the tray, then press OK. Settings and the previous version will be preserved."),
                L"DeniDesk",MB_OKCANCEL|MB_ICONINFORMATION|MB_SETFOREGROUND);
            if(response!=IDOK){Discard(package,stage);return 3;}
            if(WaitForSingleObject(parent.value,60000)!=WAIT_OBJECT_0){
                Discard(package,stage);Notice(T(L"DeniDesk всё ещё запущен. Обновление отменено, файлы не изменены.",
                    L"DeniDesk is still running. Update cancelled; the installation is unchanged."),MB_ICONWARNING);return 3;
            }
        }
        const auto committed=Commit(package,stage);
        if(!committed.error.empty()){
            if(committed.backup.empty())Discard(package,stage);
            auto text=std::wstring(T(L"Не удалось заменить приложение: ",L"Could not replace the application: "))+SafeError(committed.error);
            if(!committed.backup.empty())text+=L"\n"+std::wstring(T(L"Предыдущая версия: ",L"Previous version: "))+committed.backup.wstring();
            Notice(text,MB_ICONERROR);return 4;
        }
        if(!StartShell(installed)){
            const bool restored=RestoreBackup(installed,committed.backup);
            Notice(restored?T(L"Новая версия не запустилась. Предыдущая версия восстановлена; запусти её вручную.",
                L"The new version failed to start. The previous version was restored; start it manually."):
                std::wstring(T(L"Новая версия не запустилась. Сохранена предыдущая версия: ",L"The new version failed to start. Previous version kept at: "))+committed.backup.wstring(),MB_ICONERROR);
            return 5;
        }
        Notice(std::wstring(T(L"Новая версия запущена. Резервная папка предыдущей версии:\n",
            L"The new version started. Previous version backup:\n"))+committed.backup.wstring());
        return 0;
    } catch(...) {
        Notice(T(L"Некорректный запуск обновления. Установка не выполняется.",
                L"Invalid update launch. No installation was attempted."),MB_ICONERROR);return 1;
    }
}
