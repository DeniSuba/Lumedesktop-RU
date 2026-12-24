#include "platform/windows/denidesk_update_stage.h"
#include "vendor/nlohmann/json.hpp"
#include <windows.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>

namespace fs=std::filesystem;
using namespace lume::platform::windows::denidesk;
using Json=nlohmann::json;
void Check(bool ok,const char* why){if(!ok)throw std::runtime_error(why);}
std::string Read(const fs::path& path) {
    std::ifstream in(path,std::ios::binary);
    Check(bool(in),"read synthetic fixture");
    return {std::istreambuf_iterator<char>(in),std::istreambuf_iterator<char>()};
}
void Write(const fs::path& path,const std::string& value){
    std::ofstream out(path,std::ios::binary);out<<value;Check(bool(out),"write synthetic fixture");
}
int main(int argc,char** argv) {
    try{
        Check(argc==2,"explicit fixture root");
        const auto root=fs::absolute(fs::u8path(argv[1]));
        const auto cases=Json::parse(Read(root/"fixtures.json"));
        const auto old=root/"old-template";
        const auto oldShell=Read(old/"LumeShell.exe"),oldMarker=Read(old/"denidesk-install.json");
        const auto prepare=[&](const std::string& name){
            const auto install=root/("install-"+name);
            fs::copy(old,install,fs::copy_options::recursive);
            return install;
        };
        const auto package=[&](const std::string& name,const fs::path& installed) {
            const auto& file=cases.at(name);
            return UpdatePackage{root/fs::u8path(file.at("file").get<std::string>()),installed,"0.1.1",
                std::string(40,'b'),file.at("sha256").get<std::string>(),file.at("size").get<std::uint64_t>()};
        };
        for(const auto* name:{"traversal","case-duplicate","unlisted","wrong-commit","wrong-local","symlink"}){
            auto installed=prepare(name);const auto result=Stage(package(name,installed));
            std::cout<<name<<": "<<result.error<<"\n";
            Check(!result.error.empty()&&result.directory.empty(),"unsafe archive rejected");
            Check(Read(installed/"LumeShell.exe")==oldShell&&Read(installed/"denidesk-install.json")==oldMarker,
                "failed stage never changes current installation");
        }
        Check(!fs::exists(root/"escape.txt"),"no traversal output");
        {
            const auto installed=prepare("bad-digest");
            auto p=package("valid",installed);p.sha256=std::string(64,'c');
            Check(Stage(p).error=="update-checksum","wrong GitHub digest rejected before extraction");
        }
        {
            const auto installed=prepare("user-data");
            Write(installed/"my-data.txt","preserve me");
            Check(!Stage(package("valid",installed)).error.empty()&&Read(installed/"my-data.txt")=="preserve me",
                "unlisted user content blocks replacement and is preserved");
        }
        {
            const auto installed=prepare("cancel");const auto p=package("valid",installed);
            const auto staged=Stage(p);Check(staged.error.empty(),"valid stage before cancel");
            Discard(p,staged);Check(!fs::exists(staged.directory)&&Read(installed/"LumeShell.exe")==oldShell,
                "cancel removes verified staging only and preserves current installation");
        }
        {
            const auto installed=prepare("wrong-stage");const auto p=package("valid",installed);
            const auto staged=Stage(p);Check(staged.error.empty(),"valid stage before tamper");
            auto marker=Read(staged.directory/"denidesk-install.json");marker+=' ';
            Write(staged.directory/"denidesk-install.json",marker);
            Check(!Commit(p,staged).error.empty()&&Read(installed/"LumeShell.exe")==oldShell,"recheck exact staged manifest digest");
        }
        {
            const auto installed=prepare("blocked-move");const auto p=package("valid",installed);
            const auto staged=Stage(p);Check(staged.error.empty(),"valid stage before blocked replacement");
            HANDLE lock=CreateFileW(staged.directory.c_str(),FILE_READ_ATTRIBUTES,FILE_SHARE_READ|FILE_SHARE_WRITE,
                nullptr,OPEN_EXISTING,FILE_FLAG_BACKUP_SEMANTICS,nullptr);
            Check(lock!=INVALID_HANDLE_VALUE,"lock stage directory against rename");
            const auto result=Commit(p,staged);
            CloseHandle(lock);
            Check(!result.error.empty()&&result.backup.empty()&&Read(installed/"LumeShell.exe")==oldShell,
                "failed second move restores the exact former installation");
        }
        {
            const auto installed=prepare("valid");const auto p=package("valid",installed);
            const auto staged=Stage(p);
            std::cout<<"stage: "<<staged.error<<"\n";
            Check(staged.error.empty()&&!staged.directory.empty(),"valid streamed ZIP prepared");
            Check(Read(installed/"LumeShell.exe")==oldShell&&Read(staged.directory/"LumeShell.exe")!="",
                "prepare maintains live files");
            Check(!fs::exists(staged.directory/"Prepare-DeniDesk.ps1"),"downloaded script never extracted");
            Check(Read(staged.directory/"ui/index.html")==Read(staged.directory/"ui-recovery/index.html"),
                "exact EXE-bound UI and recovery pair");
            Check(Read(staged.directory/"WebView2Loader.dll")==Read(old/"WebView2Loader.dll"),"reuse local verified dependencies");
            const auto result=Commit(p,staged);
            Check(result.error.empty()&&fs::is_directory(result.backup),"commit retains backup");
            Check(Read(installed/"LumeShell.exe")!=oldShell&&Read(result.backup/"LumeShell.exe")==oldShell,
                "atomic rename installs new and retains old version");
            Check(RestoreBackup(installed,result.backup)&&Read(installed/"LumeShell.exe")==oldShell&&
                Read(installed/"denidesk-install.json")==oldMarker,"explicit rollback restores exact old tree");
        }
        std::cout<<"DeniDesk isolated ZIP staging and rollback passed\n";
        return 0;
    }catch(const std::exception& e){std::cerr<<"FAIL: "<<e.what()<<"\n";return 1;}
}
