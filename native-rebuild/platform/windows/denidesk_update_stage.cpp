// The bounded ZIP reader follows the existing Folia runtime extraction
// implementation, with a separate DeniDesk manifest/path admission policy.
#include "platform/windows/denidesk_update_stage.h"
#include "core/application_settings/application_settings.h"
#include "vendor/nlohmann/json.hpp"
#include <windows.h>
#include <bcrypt.h>
#include <algorithm>
#include <array>
#include <functional>
#include <string_view>
#include <map>
#include <set>
#include <stdexcept>
#include <vector>
#define MINIZ_NO_ARCHIVE_APIS
#define MINIZ_NO_DEFLATE_APIS
#define MINIZ_NO_ZLIB_APIS
#define MINIZ_NO_MALLOC
#ifdef _MSC_VER
#pragma warning(push, 0)
#endif
#include "vendor/miniz/miniz_tinfl.c"
#ifdef _MSC_VER
#pragma warning(pop)
#endif

namespace lume::platform::windows::denidesk {
namespace {
namespace fs=std::filesystem;
using Json=nlohmann::json;
constexpr std::uint64_t MaxArchive=128ULL*1024*1024, MaxUnpacked=512ULL*1024*1024, MaxFile=128ULL*1024*1024;
constexpr std::size_t MaxManifest=1024*1024;
constexpr char Marker[]="denidesk-install.json";
void Require(bool test,const char* why="update-manifest"){if(!test)throw std::runtime_error(why);}
bool Hex(std::string_view value,std::size_t length) {
    return value.size()==length&&value.find_first_not_of("0123456789abcdef")==value.npos;
}
struct Handle {
    HANDLE value=INVALID_HANDLE_VALUE;
    explicit Handle(HANDLE handle=INVALID_HANDLE_VALUE):value(handle){}
    ~Handle(){if(value&&value!=INVALID_HANDLE_VALUE)CloseHandle(value);}
    Handle(const Handle&)=delete;
};
struct Hash {
    BCRYPT_ALG_HANDLE alg=nullptr;
    BCRYPT_HASH_HANDLE hash=nullptr;
    Hash(){
        if(BCryptOpenAlgorithmProvider(&alg,BCRYPT_SHA256_ALGORITHM,nullptr,0)>=0)
            BCryptCreateHash(alg,&hash,nullptr,0,nullptr,0,0);
    }
    ~Hash(){if(hash)BCryptDestroyHash(hash);if(alg)BCryptCloseAlgorithmProvider(alg,0);}
    void Add(const void* data,std::size_t bytes){
        Require(bytes<=MAXDWORD&&hash&&BCryptHashData(hash,static_cast<PUCHAR>(const_cast<void*>(data)),
            static_cast<ULONG>(bytes),0)>=0,"update-checksum");
    }
    std::string Finish(){
        std::array<unsigned char,32> bytes{};
        Require(hash&&BCryptFinishHash(hash,bytes.data(),static_cast<ULONG>(bytes.size()),0)>=0,"update-checksum");
        std::string result;for(const auto byte:bytes){result+="0123456789abcdef"[byte>>4];result+="0123456789abcdef"[byte&15];}
        return result;
    }
};
std::wstring Native(const fs::path& path) {
    auto value=path.wstring();std::replace(value.begin(),value.end(),L'/',L'\\');
    return value.rfind(L"\\\\?\\",0)==0?value:L"\\\\?\\"+value;
}
bool SafeDirectories(const fs::path& path,bool create=false) {
    const auto drive=path.root_name().wstring();
    if(!path.is_absolute()||drive.size()!=2||drive[1]!=L':')return false;
    auto current=path.root_path();
    for(const auto& part:path.relative_path()) {
        if(part==L"."||part==L"..")return false;
        current/=part;
        auto attributes=GetFileAttributesW(Native(current).c_str());
        if(attributes==INVALID_FILE_ATTRIBUTES&&create){
            if(!CreateDirectoryW(Native(current).c_str(),nullptr)&&GetLastError()!=ERROR_ALREADY_EXISTS)return false;
            attributes=GetFileAttributesW(Native(current).c_str());
        }
        if(attributes==INVALID_FILE_ATTRIBUTES||!(attributes&FILE_ATTRIBUTE_DIRECTORY)||(attributes&FILE_ATTRIBUTE_REPARSE_POINT))return false;
    }
    return true;
}
HANDLE Open(const fs::path& path) {
    Require(SafeDirectories(path.parent_path()),"update-path");
    return CreateFileW(Native(path).c_str(),GENERIC_READ,FILE_SHARE_READ,nullptr,OPEN_EXISTING,
        FILE_FLAG_OPEN_REPARSE_POINT|FILE_FLAG_SEQUENTIAL_SCAN,nullptr);
}
std::uint64_t Size(HANDLE file) {
    BY_HANDLE_FILE_INFORMATION info{};
    Require(file!=INVALID_HANDLE_VALUE&&GetFileInformationByHandle(file,&info)&&
        !(info.dwFileAttributes&(FILE_ATTRIBUTE_DIRECTORY|FILE_ATTRIBUTE_REPARSE_POINT)),"update-path");
    return (static_cast<std::uint64_t>(info.nFileSizeHigh)<<32)|info.nFileSizeLow;
}
std::string ReadFileBounded(const fs::path& path,std::uint64_t limit) {
    Handle file(Open(path));const auto size=Size(file.value);Require(size<=limit,"update-too-large");
    std::string result(static_cast<std::size_t>(size),'\0');
    for(std::size_t at=0;at<result.size();) {
        DWORD n=0;const auto want=static_cast<DWORD>(std::min<std::size_t>(65536,result.size()-at));
        Require(ReadFile(file.value,result.data()+at,want,&n,nullptr)&&n==want,"update-cache");at+=n;
    }
    return result;
}
std::string Digest(std::string_view data){Hash h;h.Add(data.data(),data.size());return h.Finish();}
std::string FileDigest(const fs::path& path) {
    Handle file(Open(path));Require(Size(file.value)<=MaxFile,"update-too-large");
    Hash h;std::array<char,65536> bytes{};DWORD count=0;
    for(;;){Require(ReadFile(file.value,bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr),"update-cache");
        if(!count)break;h.Add(bytes.data(),count);}
    return h.Finish();
}
std::string Key(std::string value) {
    for(char& c:value)if(c>='A'&&c<='Z')c=static_cast<char>(c-'A'+'a');
    return value;
}
std::string Relative(std::string_view value) {
    Require(!value.empty()&&value.size()<=512&&value.front()!='/'&&value.back()!='/',"update-path");
    for(unsigned char c:value)Require((c>='a'&&c<='z')||(c>='A'&&c<='Z')||(c>='0'&&c<='9')||
        c=='_'||c=='.'||c=='@'||c=='+'||c==' '||c=='/'||c=='-',"update-path");
    for(std::size_t at=0;at<value.size();) {
        auto end=value.find('/',at);if(end==value.npos)end=value.size();
        const auto part=value.substr(at,end-at);
        Require(!part.empty()&&part!="."&&part!=".."&&part.front()!=' '&&part.back()!='.'&&part.back()!=' ',"update-path");
        auto base=Key(std::string(part.substr(0,part.find('.'))));
        while(!base.empty()&&(base.back()==' '||base.back()=='.'))base.pop_back();
        Require(base!="con"&&base!="prn"&&base!="aux"&&base!="nul"&&
            !(base.size()==4&&(base.substr(0,3)=="com"||base.substr(0,3)=="lpt")&&base[3]>='1'&&base[3]<='9'),"update-path");
        at=end+1;
    }
    return std::string(value);
}
bool Starts(std::string_view value,std::string_view prefix){return value.substr(0,prefix.size())==prefix;}
struct Entry {std::string path;std::uint64_t offset,bytes,compressed;unsigned method;bool directory;};
class Archive {
    std::string bytes_;
public:
    explicit Archive(const UpdatePackage& p):bytes_(ReadFileBounded(p.archive,MaxArchive)) {
        Require(bytes_.size()==p.size&&p.size>=22&&Hex(p.sha256,64)&&Digest(bytes_)==p.sha256,"update-checksum");
    }
    std::uint64_t SizeBytes()const{return bytes_.size();}
    const unsigned char* At(std::uint64_t offset,std::uint64_t count)const{
        Require(offset<=bytes_.size()&&count<=bytes_.size()-offset,"update-archive");
        return reinterpret_cast<const unsigned char*>(bytes_.data())+offset;
    }
    unsigned U16(std::uint64_t off)const{const auto* p=At(off,2);return p[0]|(unsigned(p[1])<<8);}
    std::uint32_t U32(std::uint64_t off)const{return U16(off)|(std::uint32_t(U16(off+2))<<16);}
    std::map<std::string,Entry> Entries()const {
        auto end=SizeBytes()-22;const auto first=SizeBytes()>65557?SizeBytes()-65557:0;
        for(;;){if(U32(end)==0x06054b50&&end+22+U16(end+20)==SizeBytes())break;
            Require(end>first,"update-archive");--end;}
        Require(U16(end+4)==0&&U16(end+6)==0&&U16(end+8)==U16(end+10),"update-archive");
        const auto count=U16(end+10);Require(count>0&&count<=4096,"update-archive");
        const auto central=U32(end+16),centralSize=U32(end+12);
        Require(std::uint64_t(central)+centralSize==end,"update-archive");
        std::uint64_t at=central,unpacked=0;std::map<std::string,Entry> out;
        std::vector<std::pair<std::uint64_t,std::uint64_t>> ranges;
        for(unsigned i=0;i<count;++i){
            Require(U32(at)==0x02014b50,"update-archive");At(at,46);
            const auto flags=U16(at+8),method=U16(at+10),nameSize=U16(at+28);
            const auto external=U32(at+38),mode=(external>>16)&0170000u;
            Require((flags&~(8u|0x800u|6u))==0&&(method==0||method==8)&&U16(at+34)==0&&
                !(external&FILE_ATTRIBUTE_REPARSE_POINT)&&(mode==0||mode==0100000u||mode==0040000u),"update-archive");
            const std::string name(reinterpret_cast<const char*>(At(at+46,nameSize)),nameSize);
            Require(!name.empty(),"update-archive");const bool dir=name.back()=='/';
            Require(mode==0||(dir?mode==0040000u:mode==0100000u),"update-archive");
            const auto path=Relative(dir?std::string_view(name).substr(0,name.size()-1):name);
            const auto compressed=U32(at+20),bytes=U32(at+24),local=U32(at+42);
            Require(compressed!=MAXDWORD&&bytes!=MAXDWORD&&local!=MAXDWORD&&
                bytes<=MaxFile&&bytes<=MaxUnpacked-unpacked&&(!dir||(!bytes&&!compressed))&&
                (method!=0||compressed==bytes),"update-archive");unpacked+=bytes;
            Require(U32(local)==0x04034b50&&U16(local+8)==method&&U16(local+6)==flags,"update-archive");
            const auto localName=U16(local+26),extra=U16(local+28);
            Require(localName==nameSize&&std::string(reinterpret_cast<const char*>(At(std::uint64_t(local)+30,nameSize)),nameSize)==name,"update-archive");
            const auto data=std::uint64_t(local)+30+localName+extra;
            Require(data<=central&&compressed<=central-data,"update-archive");
            Require(out.emplace(Key(path),Entry{path,data,bytes,compressed,method,dir}).second,"update-archive");
            ranges.emplace_back(local,data+compressed);
            at+=46ULL+nameSize+U16(at+30)+U16(at+32);Require(at<=end,"update-archive");
        }
        Require(at==end,"update-archive");std::sort(ranges.begin(),ranges.end());
        for(std::size_t i=1;i<ranges.size();++i)Require(ranges[i-1].second<=ranges[i].first,"update-archive");
        return out;
    }
    template<class Sink>void Extract(const Entry& e,Sink sink)const{
        Require(!e.directory,"update-archive");const auto* data=At(e.offset,e.compressed);
        std::uint64_t written=0;
        const auto write=[&](const void* input,std::size_t n){Require(n<=e.bytes-written,"update-archive");sink(input,n);written+=n;};
        if(e.method==0){
            for(std::uint64_t at=0;at<e.bytes;){const auto n=static_cast<std::size_t>(std::min<std::uint64_t>(65536,e.bytes-at));
                write(data+at,n);at+=n;}
        }else{
            tinfl_decompressor decoder{};tinfl_init(&decoder);
            std::array<mz_uint8,TINFL_LZ_DICT_SIZE> output{};std::size_t in=0,out=0;
            for(;;){
                auto inputSize=static_cast<std::size_t>(e.compressed)-in,outputSize=output.size()-out;
                const auto status=tinfl_decompress(&decoder,data+in,&inputSize,output.data(),output.data()+out,&outputSize,0);
                in+=inputSize;write(output.data()+out,outputSize);out=(out+outputSize)%output.size();
                if(status==TINFL_STATUS_DONE){Require(in==e.compressed,"update-archive");break;}
                Require(status==TINFL_STATUS_HAS_MORE_OUTPUT&&(inputSize||outputSize),"update-archive");
            }
        }
        Require(written==e.bytes,"update-archive");
    }
    std::string Text(const Entry& e)const{
        Require(e.bytes<=MaxManifest,"update-archive");std::string result;
        Extract(e,[&](const void* data,std::size_t n){result.append(static_cast<const char*>(data),n);});
        return result;
    }
};
struct FileRecord{std::string path,kind,sha256;};
struct Manifest{std::string bytes,version,commit;std::vector<FileRecord> files;};
const std::set<std::string>& RequiredOwned(){
    static const std::set<std::string> files{
        "LumeShell.exe","LumeLauncher.exe","LumeIconHost.exe","LumeGlass.dll","LumeGlass.NOTICE",
        "LumeMinimizeHost32.exe","LumeMinimizeHost64.exe","LumeMinimizeHook32.dll","LumeMinimizeHook64.dll",
        "LumeMinimize.NOTICE.md","LumeMinimize.SOURCES.md","wallpaper-runtime/lume-mpv-stream.dll","LICENSE",
        "THIRD-PARTY.md","README.DeniDesk.md","DeniDeskUpdater.exe","miniz-LICENSE.txt","miniz-SOURCES.md"};
    return files;
}
bool Owned(std::string_view kind){return kind=="owned"||kind=="ui-owned";}
std::string Recovery(const std::string& path){return "ui-recovery/"+path.substr(3);}
Manifest ParseManifest(std::string bytes,std::string_view version,std::string_view commit={}) {
    Require(bytes.size()<=MaxManifest&&bytes.find('\0')==bytes.npos,"update-manifest");
    std::vector<std::set<std::string>> keys;
    const auto doc=Json::parse(bytes,[&](int depth,Json::parse_event_t event,Json& value){
        Require(depth<=8,"update-manifest");
        if(event==Json::parse_event_t::object_start)keys.emplace_back();
        if(event==Json::parse_event_t::key)Require(!keys.empty()&&keys.back().insert(value.get<std::string>()).second,"update-manifest");
        if(event==Json::parse_event_t::object_end)keys.pop_back();
        return true;
    });
    Require(doc.is_object()&&doc.size()==4&&doc.at("version").is_number_integer()&&doc.at("version")==1&&
        doc.at("productVersion").is_string()&&std::string_view(doc.at("productVersion").get_ref<const std::string&>())==version,"update-manifest");
    Manifest result{std::move(bytes),doc.at("productVersion").get<std::string>(),doc.at("commit").get<std::string>(),{}};
    Require(Hex(result.commit,40)&&(commit.empty()||result.commit==commit),"update-manifest");
    const auto& files=doc.at("files");
    Require(files.is_array()&&!files.empty()&&files.size()<=2048,"update-manifest");
    std::set<std::string> names,owned;
    for(const auto& entry:files){
        Require(entry.is_object()&&entry.size()==3,"update-manifest");
        FileRecord f{Relative(entry.at("path").get<std::string>()),entry.at("kind").get<std::string>(),entry.at("sha256").get<std::string>()};
        const auto key=Key(f.path);
        Require(Hex(f.sha256,64)&&names.insert(key).second,"update-manifest");
        if(f.kind=="owned"){Require(RequiredOwned().count(f.path)!=0,"update-manifest");owned.insert(f.path);}
        else if(f.kind=="local")Require(f.path=="WebView2Loader.dll"||f.path=="WebView2-LICENSE.txt"||
            f.path=="WebView2-NOTICE.txt"||Starts(f.path,"taskbar-runtime/"),"update-manifest");
        else if(f.kind=="player")Require(f.path=="wallpaper-runtime/mpv.exe"||f.path=="wallpaper-runtime/d3dcompiler_43.dll","update-manifest");
        else{
            Require((f.kind=="ui"||f.kind=="ui-owned")&&Starts(f.path,"ui/")&&f.path.size()>3,"update-manifest");
            if(f.kind=="ui-owned"){
                const auto extension=Key(fs::u8path(f.path).extension().u8string());
                Require(extension==".js"||extension==".mjs"||extension==".css"||extension==".html"||
                    extension==".json"||extension==".txt"||extension==".md","update-manifest");
            }
        }
        result.files.push_back(std::move(f));
    }
    Require(owned==RequiredOwned()&&names.count("ui/index.html")&&names.count("ui/bridge.js")&&
        names.count("webview2loader.dll")&&names.count("taskbar-runtime/sha256sums.txt")&&
        names.count("wallpaper-runtime/mpv.exe")&&names.count("wallpaper-runtime/d3dcompiler_43.dll"),"update-manifest");
    return result;
}
void Write(const fs::path& path,const std::function<void(const std::function<void(const void*,std::size_t)>&)>& producer) {
    Require(SafeDirectories(path.parent_path(),true),"update-path");
    Handle output(CreateFileW(Native(path).c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,
        FILE_ATTRIBUTE_NORMAL|FILE_FLAG_OPEN_REPARSE_POINT,nullptr));
    Require(output.value!=INVALID_HANDLE_VALUE,"update-cache");
    producer([&](const void* data,std::size_t bytes){
        DWORD count=0;Require(bytes<=MAXDWORD&&(!bytes||(WriteFile(output.value,data,static_cast<DWORD>(bytes),&count,nullptr)&&count==bytes)),"update-cache");
    });
    Require(FlushFileBuffers(output.value)!=FALSE,"update-cache");
}
void Copy(const fs::path& source,const fs::path& target) {
    Handle input(Open(source));Require(Size(input.value)<=MaxFile,"update-too-large");
    Write(target,[&](const auto& write){
        std::array<char,65536> bytes{};DWORD count=0;
        for(;;){Require(ReadFile(input.value,bytes.data(),static_cast<DWORD>(bytes.size()),&count,nullptr),"update-cache");
            if(!count)break;write(bytes.data(),count);}
    });
}
void VerifyTree(const fs::path& root,const Manifest& manifest) {
    Require(SafeDirectories(root),"update-path");
    std::map<std::string,std::string> expected;
    for(const auto& f:manifest.files){
        expected.emplace(Key(f.path),f.sha256);
        if(Starts(f.path,"ui/"))expected.emplace(Key(Recovery(f.path)),f.sha256);
    }
    expected.emplace(Marker,Digest(manifest.bytes));
    for(const auto& entry:fs::recursive_directory_iterator(root)){
        const auto attr=GetFileAttributesW(Native(entry.path()).c_str());
        Require(attr!=INVALID_FILE_ATTRIBUTES&&!(attr&FILE_ATTRIBUTE_REPARSE_POINT),"update-path");
        if(attr&FILE_ATTRIBUTE_DIRECTORY)continue;
        const auto rel=Relative(entry.path().lexically_relative(root).generic_u8string());
        const auto found=expected.find(Key(rel));
        Require(found!=expected.end()&&FileDigest(entry.path())==found->second,"update-checksum");
        expected.erase(found);
    }
    Require(expected.empty(),"update-checksum");
}
std::string Random() {
    std::array<unsigned char,16> bytes{};
    Require(BCryptGenRandom(nullptr,bytes.data(),static_cast<ULONG>(bytes.size()),BCRYPT_USE_SYSTEM_PREFERRED_RNG)>=0,"update-cache");
    std::string result;for(const auto byte:bytes){result+="0123456789abcdef"[byte>>4];result+="0123456789abcdef"[byte&15];}return result;
}
fs::path Sibling(const fs::path& installed,std::wstring_view label){
    const auto random=Random();return installed.parent_path()/(installed.filename().wstring()+std::wstring(label)+std::wstring(random.begin(),random.end()));
}
bool IsSibling(const fs::path& installed,const fs::path& other,std::wstring_view label) {
    if(other.parent_path()!=installed.parent_path())return false;
    const auto name=other.filename().wstring(),prefix=installed.filename().wstring()+std::wstring(label);
    return name.rfind(prefix,0)==0&&name.size()==prefix.size()+32&&
        name.find_first_not_of(L"0123456789abcdef",prefix.size())==std::wstring::npos;
}
void ClearStage(const fs::path& stage) noexcept {
    try{
        if(stage.empty()||!SafeDirectories(stage))return;
        for(const auto& item:fs::recursive_directory_iterator(stage)){
            const auto attr=GetFileAttributesW(Native(item.path()).c_str());
            if(attr==INVALID_FILE_ATTRIBUTES||(attr&FILE_ATTRIBUTE_REPARSE_POINT))return;
        }
        std::error_code ec;fs::remove_all(stage,ec);
    }catch(...){}
}
Manifest Old(const fs::path& installed) {
    Require(!installed.filename().empty()&&SafeDirectories(installed),"update-path");
    return ParseManifest(ReadFileBounded(installed/Marker,MaxManifest),application_settings::DeniDeskVersion);
}
Manifest New(const UpdatePackage& p,const fs::path& stage) {
    const auto comparison=application_settings::CompareVersions(p.version,application_settings::DeniDeskVersion);
    Require(comparison&&*comparison>0&&Hex(p.commit,40),"update-version");
    return ParseManifest(ReadFileBounded(stage/Marker,MaxManifest),p.version,p.commit);
}
}
StagedUpdate Stage(const UpdatePackage& p) noexcept {
    fs::path stage;bool created=false;
    try{
        const auto old=Old(p.installed);VerifyTree(p.installed,old);
        const auto comparison=application_settings::CompareVersions(p.version,application_settings::DeniDeskVersion);
        Require(comparison&&*comparison>0&&Hex(p.commit,40),"update-version");
        Archive zip(p);auto entries=zip.Entries();
        const auto manifestEntry=entries.find("preview-manifest.json");
        Require(manifestEntry!=entries.end()&&manifestEntry->second.path=="preview-manifest.json","update-manifest");
        const auto manifest=ParseManifest(zip.Text(manifestEntry->second),p.version,p.commit);entries.erase(manifestEntry);
        // The script is never extracted or executed. It is included for manual initial preparation only.
        const auto script=entries.find("prepare-denidesk.ps1");
        if(script!=entries.end()){Require(!script->second.directory&&script->second.path=="Prepare-DeniDesk.ps1","update-archive");entries.erase(script);}
        stage=Sibling(p.installed,L".denidesk-stage-");
        Require(CreateDirectoryW(Native(stage).c_str(),nullptr)!=FALSE,"update-cache");created=true;
        for(const auto& f:manifest.files){
            const auto target=stage/fs::u8path(f.path);
            if(Owned(f.kind)){
                const auto key=Key("payload/"+f.path);
                const auto found=entries.find(key);
                Require(found!=entries.end()&&found->second.path=="payload/"+f.path,"update-archive");
                Write(target,[&](const auto& write){zip.Extract(found->second,write);});
                entries.erase(found);
            }else Copy(p.installed/fs::u8path(f.path),target);
            Require(FileDigest(target)==f.sha256,"update-checksum");
            if(Starts(f.path,"ui/"))Copy(target,stage/fs::u8path(Recovery(f.path)));
        }
        for(const auto& leftover:entries)Require(leftover.second.directory&&
            (leftover.first=="payload"||Starts(leftover.first,"payload/")),"update-archive");
        Write(stage/Marker,[&](const auto& write){write(manifest.bytes.data(),manifest.bytes.size());});
        VerifyTree(stage,manifest);return {stage,{},Digest(manifest.bytes)};
    }catch(const std::exception& e){if(created)ClearStage(stage);return {{},e.what(),{}};}
    catch(...){if(created)ClearStage(stage);return {{},"update-cache",{}};}
}
CommitResult Commit(const UpdatePackage& p,const StagedUpdate& staged) noexcept {
    fs::path backup;
    try{
        Require(staged.error.empty()&&IsSibling(p.installed,staged.directory,L".denidesk-stage-"),"update-path");
        VerifyTree(p.installed,Old(p.installed));
        const auto next=New(p,staged.directory);
        Require(Hex(staged.manifestSha256,64)&&Digest(next.bytes)==staged.manifestSha256,"update-checksum");
        VerifyTree(staged.directory,next);
        backup=Sibling(p.installed,L".denidesk-rollback-");
        const auto liveNative=Native(p.installed),backupNative=Native(backup),stageNative=Native(staged.directory);
        Require(MoveFileExW(liveNative.c_str(),backupNative.c_str(),MOVEFILE_WRITE_THROUGH)!=FALSE,"update-install-cancelled");
        if(MoveFileExW(stageNative.c_str(),liveNative.c_str(),MOVEFILE_WRITE_THROUGH))return {backup,{}};
        if(MoveFileExW(backupNative.c_str(),liveNative.c_str(),MOVEFILE_WRITE_THROUGH))return {{},"update-cache"};
        return {backup,"update-rollback"};
    }catch(const std::exception& e){return {{},e.what()};}catch(...){return {{},"update-cache"};}
}
void Discard(const UpdatePackage& p,const StagedUpdate& staged) noexcept {
    try{
        if(!staged.error.empty()||!IsSibling(p.installed,staged.directory,L".denidesk-stage-"))return;
        const auto manifest=New(p,staged.directory);
        Require(Digest(manifest.bytes)==staged.manifestSha256,"update-checksum");
        VerifyTree(staged.directory,manifest);
        ClearStage(staged.directory);
    }catch(...){}
}
bool RestoreBackup(const fs::path& installed,const fs::path& backup) noexcept {
    try{
        Require(IsSibling(installed,backup,L".denidesk-rollback-")&&SafeDirectories(installed)&&SafeDirectories(backup),"update-path");
        VerifyTree(backup,Old(backup));const auto rejected=Sibling(installed,L".denidesk-rejected-");
        const auto liveNative=Native(installed),backupNative=Native(backup),rejectedNative=Native(rejected);
        Require(MoveFileExW(liveNative.c_str(),rejectedNative.c_str(),MOVEFILE_WRITE_THROUGH)!=FALSE,"update-rollback");
        if(MoveFileExW(backupNative.c_str(),liveNative.c_str(),MOVEFILE_WRITE_THROUGH))return true;
        MoveFileExW(rejectedNative.c_str(),liveNative.c_str(),MOVEFILE_WRITE_THROUGH);
    }catch(...){}
    return false;
}
}
