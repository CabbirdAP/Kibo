#include "kibo/skin_records.hpp"
#include <Windows.h>
#include <nlohmann/json.hpp>
#include <array>
#include <atomic>
#include <charconv>
#include <cstdint>
#include <fstream>
#include <limits>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <stdexcept>
#include <vector>

namespace kibo {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;
constexpr std::size_t maximum_size = 4 * 1024 * 1024;
constexpr std::size_t maximum_entries = 65536;
constexpr std::array<const char*,4> flag_names{"heroSkins","playerDress","petSkins","dormSkins"};
struct Color { std::uint32_t index{}, color{}; };
struct Part { std::uint32_t type{}, id{}, stocks{}; std::vector<Color> colors; std::vector<std::uint32_t> formulas; };
struct Meta { std::uint32_t sex{}, clothes{}; bool wear{true}; };
struct Records {
    std::array<bool,4> flags{};
    std::map<std::int32_t,std::int32_t> heroes, dorm;
    std::map<std::uint64_t,std::uint32_t> pets;
    std::optional<Meta> meta;
    std::vector<Part> parts;
};
[[noreturn]] void Fail(std::string message) { throw std::runtime_error(std::move(message)); }
void Size(std::size_t count) { if (count > maximum_entries) Fail("Skin record collection exceeds 65536 entries"); }
std::string_view TrimNumber(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n\v\f");
    if (first == std::string_view::npos) return {};
    text = text.substr(first, text.find_last_not_of(" \t\r\n\v\f") - first + 1);
    if (text.starts_with('+')) text.remove_prefix(1);
    return text;
}
template<class T> T Decimal(std::string_view text) {
    text = TrimNumber(text); T value{};
    if (text.empty()) Fail("Invalid or out-of-range decimal skin identifier");
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    // Original atoi/strtoul accepted numeric prefixes and overflow. Strict
    // validation prevents a malformed external file from changing another ID.
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size()) Fail("Invalid or out-of-range decimal skin identifier");
    return value;
}
std::vector<std::string_view> Split(std::string_view text, char separator) {
    std::vector<std::string_view> fields;
    for (;;) {
        const auto end = text.find(separator); fields.push_back(text.substr(0, end)); Size(fields.size());
        if (end == std::string_view::npos) return fields;
        text.remove_prefix(end + 1);
    }
}
std::uint64_t Unsigned(const Json& value, std::uint64_t maximum) {
    if (!value.is_number_integer()) Fail("Skin record identifier must be an integer");
    if (!value.is_number_unsigned() && value.get<std::int64_t>() < 0) Fail("Skin record identifier must be unsigned");
    const auto number = value.get<std::uint64_t>();
    if (number > maximum) Fail("Skin record identifier exceeds its managed integer range");
    return number;
}
std::uint32_t U32(const Json& value) { return static_cast<std::uint32_t>(Unsigned(value, UINT32_MAX)); }
std::int32_t I32(const Json& value) {
    if (!value.is_number_integer()) Fail("Skin record value must be an integer");
    if (value.is_number_unsigned()) return static_cast<std::int32_t>(Unsigned(value, INT32_MAX));
    const auto number = value.get<std::int64_t>();
    if (number < INT32_MIN || number > INT32_MAX) Fail("Skin record value exceeds int32 range");
    return static_cast<std::int32_t>(number);
}
Json ToJson(const Records& records) {
    Json flags=Json::object(),heroes=Json::object(),pets=Json::object(),dorm=Json::object(),parts=Json::array();
    for (std::size_t i=0;i<flag_names.size();++i) flags[flag_names[i]]=records.flags[i];
    for (const auto& [id,skin]:records.heroes) heroes[std::to_string(id)]=skin;
    for (const auto& [id,skin]:records.pets) pets[std::to_string(id)]=skin;
    for (const auto& [id,skin]:records.dorm) dorm[std::to_string(id)]=skin;
    for (const auto& part:records.parts) {
        Json colors=Json::array();
        for (const auto& color:part.colors) colors.push_back({{"index",color.index},{"colorId",color.color}});
        parts.push_back({{"type",part.type},{"id",part.id},{"stocks",part.stocks},{"colors",std::move(colors)},{"colorFormularIds",part.formulas}});
    }
    Json meta=nullptr;
    if (records.meta) meta={{"sex",records.meta->sex},{"clothesid",records.meta->clothes},{"wear",records.meta->wear}};
    return {{"schemaVersion",1},{"format","kibo.skins.cfg"},{"unlocks",std::move(flags)},
            {"heroes",std::move(heroes)},{"pets",std::move(pets)},{"dorm",std::move(dorm)},
            {"player",{{"meta",std::move(meta)},{"parts",std::move(parts)}}}};
}
Records FromJson(std::string_view source) {
    if (source.size()>maximum_size) Fail("Skin records JSON exceeds 4 MiB");
    const auto document=Json::parse(source);
    if (!document.is_object() || !document.contains("schemaVersion") || !document.at("schemaVersion").is_number_integer() ||
        document.at("schemaVersion")!=1 || document.value("format",std::string{})!="kibo.skins.cfg")
        Fail("Expected kibo.skins.cfg native records schema 1, not world selection JSON");
    Records records;
    if (document.contains("unlocks")) {
        const auto& flags=document.at("unlocks"); if (!flags.is_object()) Fail("Skin unlock flags must be an object");
        for (std::size_t i=0;i<flag_names.size();++i) if (flags.contains(flag_names[i])) {
            if (!flags.at(flag_names[i]).is_boolean()) Fail("Skin unlock flag must be Boolean");
            records.flags[i]=flags.at(flag_names[i]).get<bool>();
        }
    }
    const auto map=[&](const char* name,auto parse) {
        if (!document.contains(name)) return;
        const auto& values=document.at(name); if (!values.is_object()) Fail(std::string(name)+" skin records must be an object"); Size(values.size());
        for (const auto& [key,value]:values.items()) parse(key,value);
    };
    map("heroes",[&](const std::string& key,const Json& value) {
        const auto id=Decimal<std::int32_t>(key),skin=I32(value);
        if (id<=0 || skin<=0) Fail("Hero configId and skin must both be positive int32");
        if (!records.heroes.emplace(id,skin).second) Fail("Hero configId is duplicated after decimal normalization");
    });
    map("pets",[&](const std::string& key,const Json& value) {
        const auto id=Decimal<std::uint64_t>(key);const auto skin=U32(value);
        if (!id || !skin) Fail("Pet GUID and uint32 skin must both be nonzero");
        if (!records.pets.emplace(id,skin).second) Fail("Pet GUID is duplicated after decimal normalization");
    });
    map("dorm",[&](const std::string& key,const Json& value) {
        const auto id=Decimal<std::int32_t>(key),skin=I32(value);
        if (id<=0 || !skin) Fail("Dorm hero must be positive and signed selection nonzero");
        if (!records.dorm.emplace(id,skin).second) Fail("Dorm hero is duplicated after decimal normalization");
    });
    if (document.contains("player")) {
        const auto& player=document.at("player"); if (!player.is_object()) Fail("Player skin record must be an object");
        if (player.contains("meta") && !player.at("meta").is_null()) {
            const auto& meta=player.at("meta");
            if (!meta.is_object() || !meta.at("wear").is_boolean()) Fail("Player wear must be Boolean");
            records.meta=Meta{U32(meta.at("sex")),U32(meta.at("clothesid")),meta.at("wear").get<bool>()};
        }
        if (player.contains("parts")) {
            const auto& parts=player.at("parts"); if (!parts.is_array()) Fail("Player parts must be an array"); Size(parts.size());
            for (const auto& value:parts) {
                if (!value.is_object()) Fail("Player part must be an object");
                Part part{U32(value.at("type")),U32(value.at("id")),U32(value.at("stocks")),{}, {}};
                if (!part.id) Fail("Player part ID must be nonzero");
                if (value.contains("colors")) {
                    const auto& colors=value.at("colors"); if (!colors.is_array()) Fail("Player colors must be an array"); Size(colors.size());
                    for (const auto& color:colors) {
                        if (!color.is_object()) Fail("Player color pair must be an object");
                        part.colors.push_back({U32(color.at("index")),U32(color.at("colorId"))});
                    }
                }
                if (value.contains("colorFormularIds")) {
                    const auto& formulas=value.at("colorFormularIds"); if (!formulas.is_array()) Fail("Player color formulas must be an array"); Size(formulas.size());
                    for (const auto& formula:formulas) part.formulas.push_back(U32(formula));
                }
                records.parts.push_back(std::move(part));
            }
        }
    }
    // Original 0x180001B00 defaults used by part-only legacy files.
    if (!records.parts.empty() && !records.meta) records.meta=Meta{};
    return records;
}
void ParseLine(std::string_view line,Records& records) {
    if (line.empty() || line.front()=='#') return;
    const auto equals=line.find('='); if (equals==std::string_view::npos) return;
    const auto key=line.substr(0,equals),value=line.substr(equals+1);
    for (std::size_t i=0;i<flag_names.size();++i) if (key==std::string("unlock.")+flag_names[i]) {
        // Exact original semantics: only the one-byte string "0" is false.
        records.flags[i]=value!="0"; return;
    }
    if (key.starts_with("hero.")) {
        const auto id=Decimal<std::int32_t>(key.substr(5)),skin=Decimal<std::int32_t>(value);
        if (id>0 && skin>0) records.heroes[id]=skin;
        Size(records.heroes.size()); return;
    }
    if (key.starts_with("pet.")) {
        const auto id=Decimal<std::uint64_t>(key.substr(4));const auto skin=Decimal<std::uint32_t>(value);
        if (id && skin) records.pets[id]=skin;
        Size(records.pets.size()); return;
    }
    if (key.starts_with("dorm.")) {
        const auto id=Decimal<std::int32_t>(key.substr(5)),skin=Decimal<std::int32_t>(value);
        if (id>0 && skin) records.dorm[id]=skin;
        Size(records.dorm.size()); return;
    }
    if (key=="player.meta") {
        const auto fields=Split(value,',');
        if (fields.size()<2 || fields.size()>3) Fail("Player meta requires sex,clothesid[,wear]");
        records.meta=Meta{Decimal<std::uint32_t>(fields[0]),Decimal<std::uint32_t>(fields[1]),fields.size()==2 || fields[2].empty() || Decimal<std::uint32_t>(fields[2])!=0};return;
    }
    if (key=="player.part") {
        const auto fields=Split(value,'|');
        if (fields.size()<3 || fields.size()>5) Fail("Player part requires type|id|stocks[|colors|colorFormularIds]");
        Part part{Decimal<std::uint32_t>(fields[0]),Decimal<std::uint32_t>(fields[1]),Decimal<std::uint32_t>(fields[2]),{}, {}};
        if (!part.id) return;
        if (fields.size()>3 && !fields[3].empty()) for (const auto pair:Split(fields[3],',')) {
            if (pair.empty()) continue; const auto values=Split(pair,':');
            if (values.size()!=2) Fail("Player color requires index:colorId");
            part.colors.push_back({Decimal<std::uint32_t>(values[0]),Decimal<std::uint32_t>(values[1])});
        }
        if (fields.size()>4 && !fields[4].empty()) for (const auto formula:Split(fields[4],','))
            if (!formula.empty()) part.formulas.push_back(Decimal<std::uint32_t>(formula));
        records.parts.push_back(std::move(part));Size(records.parts.size());
        if (!records.meta) records.meta=Meta{};
    }
}
std::string FormatRecords(const Records& records) {
    std::ostringstream output;output.imbue(std::locale::classic());
    output<<"# Kibo Local Skins (auto-saved)\n";
    for (std::size_t i=0;i<flag_names.size();++i) output<<"unlock."<<flag_names[i]<<'='<<(records.flags[i]?1:0)<<'\n';
    for (const auto& [id,skin]:records.heroes) output<<"hero."<<id<<'='<<skin<<'\n';
    for (const auto& [id,skin]:records.pets) output<<"pet."<<id<<'='<<skin<<'\n';
    for (const auto& [id,skin]:records.dorm) output<<"dorm."<<id<<'='<<skin<<'\n';
    // Writer 0x18004E3B0 and the original runtime ignore an empty parts list.
    if (!records.parts.empty()) {
        const auto meta=records.meta.value_or(Meta{});
        output<<"player.meta="<<meta.sex<<','<<meta.clothes<<','<<(meta.wear?1:0)<<'\n';
        for (const auto& part:records.parts) {
            output<<"player.part="<<part.type<<'|'<<part.id<<'|'<<part.stocks<<'|';
            for (std::size_t i=0;i<part.colors.size();++i) {
                if (i) output<<',';output<<part.colors[i].index<<':'<<part.colors[i].color;
            }
            output<<'|';
            for (std::size_t i=0;i<part.formulas.size();++i) { if (i) output<<',';output<<part.formulas[i]; }
            output<<'\n';
        }
    }
    auto text=output.str(); if (text.size()>maximum_size) Fail("Formatted skins.cfg exceeds 4 MiB");return text;
}
bool Reparse(const fs::path& path) {
    const auto attributes=GetFileAttributesW(path.c_str());
    if (attributes==INVALID_FILE_ATTRIBUTES) {
        const auto code=GetLastError();
        if (code==ERROR_FILE_NOT_FOUND || code==ERROR_PATH_NOT_FOUND) return false;
        Fail("Cannot inspect skins.cfg path ("+std::to_string(code)+")");
    }
    return (attributes&FILE_ATTRIBUTE_REPARSE_POINT)!=0;
}
bool SamePath(const fs::path& a,const fs::path& b) { return CompareStringOrdinal(a.c_str(),-1,b.c_str(),-1,TRUE)==CSTR_EQUAL; }
fs::path Target(const fs::path& root,bool create) {
    if (root.empty()) Fail("Skin record runtime directory is empty");
    const auto directory=fs::absolute(root).lexically_normal();
    if (create) fs::create_directories(directory);
    if (!fs::is_directory(directory)) Fail("Skin record runtime directory does not exist");
    const auto canonical=fs::canonical(directory),path=canonical/L"skins.cfg";
    if (Reparse(path)) Fail("skins.cfg cannot be a link or reparse point");
    if (fs::exists(path) && (!fs::is_regular_file(path) || !SamePath(fs::canonical(path).parent_path(),canonical)))
        Fail("skins.cfg must be a regular file within the runtime directory");
    return path;
}
void WriteAtomic(const fs::path& path,const std::string& text) {
    static std::atomic<unsigned long> sequence{};fs::path staging;HANDLE file=INVALID_HANDLE_VALUE;
    for (unsigned attempt=0;attempt<32;++attempt) {
        staging=path.wstring()+L".tmp-"+std::to_wstring(GetCurrentProcessId())+L"-"+std::to_wstring(++sequence);
        file=CreateFileW(staging.c_str(),GENERIC_WRITE,0,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL|FILE_FLAG_WRITE_THROUGH,nullptr);
        if (file!=INVALID_HANDLE_VALUE) break;
        const auto code=GetLastError(); if (code!=ERROR_FILE_EXISTS && code!=ERROR_ALREADY_EXISTS) Fail("Cannot create skin staging file ("+std::to_string(code)+")");
    }
    if (file==INVALID_HANDLE_VALUE) Fail("Cannot allocate skin staging file");
    DWORD written{};
    const bool good=WriteFile(file,text.data(),static_cast<DWORD>(text.size()),&written,nullptr) && written==text.size() && FlushFileBuffers(file);
    const auto write_error=GetLastError();CloseHandle(file);
    if (!good) { DeleteFileW(staging.c_str());Fail("Cannot write skins.cfg ("+std::to_string(write_error)+")"); }
    if (!MoveFileExW(staging.c_str(),path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        const auto code=GetLastError();DeleteFileW(staging.c_str());Fail("Cannot replace skins.cfg ("+std::to_string(code)+")");
    }
}
}

bool SkinRecords::Parse(std::string_view cfg,std::string& records_json,std::string& error) {
    error.clear();
    try {
        if (cfg.size()>maximum_size || cfg.find('\0')!=std::string_view::npos) Fail("Invalid skins.cfg size or embedded NUL");
        if (cfg.starts_with("\xEF\xBB\xBF")) cfg.remove_prefix(3);
        Records records;std::size_t line_number{};
        while (!cfg.empty()) {
            const auto end=cfg.find('\n');auto line=cfg.substr(0,end);++line_number;
            if (line.ends_with('\r')) line.remove_suffix(1);
            try { ParseLine(line,records); } catch (const std::exception& failure) { Fail("skins.cfg line "+std::to_string(line_number)+": "+failure.what()); }
            if (end==std::string_view::npos) break;cfg.remove_prefix(end+1);
        }
        records_json=ToJson(records).dump();return true;
    } catch (const std::exception& failure) { error=failure.what();return false; }
}
bool SkinRecords::Format(std::string_view records_json,std::string& cfg,std::string& error) {
    error.clear();
    try { auto text=FormatRecords(FromJson(records_json));cfg=std::move(text);return true; }
    catch (const std::exception& failure) { error=failure.what();return false; }
}
bool SkinRecords::Load(const fs::path& runtime_root,std::string& records_json,bool& found,std::string& error) {
    error.clear();found=false;
    try {
        if (runtime_root.empty()) Fail("Skin record runtime directory is empty");
        if (!fs::exists(runtime_root)) return true;
        const auto path=Target(runtime_root,false);if (!fs::exists(path)) return true;
        const auto size=fs::file_size(path);if (size>maximum_size) Fail("skins.cfg exceeds 4 MiB");
        std::ifstream stream(path,std::ios::binary);if (!stream) Fail("Cannot open skins.cfg");
        std::string text(static_cast<std::size_t>(size),'\0');stream.read(text.data(),static_cast<std::streamsize>(size));
        if (!stream || stream.gcount()!=static_cast<std::streamsize>(size)) Fail("Cannot read complete skins.cfg");
        if (!Parse(text,records_json,error)) return false;
        found=true;return true;
    } catch (const std::exception& failure) { error=failure.what();return false; }
}
bool SkinRecords::Save(const fs::path& runtime_root,std::string_view records_json,std::string& error) {
    error.clear();
    try {
        std::string text;if (!Format(records_json,text,error)) return false;
        // Original Windows ofstream is opened in text mode (trunc|out), so
        // source LF becomes CRLF on disk. Parse accepts either representation.
        std::string disk;disk.reserve(text.size());
        for (const auto character:text) { if (character=='\n') disk+='\r';disk+=character; }
        if (disk.size()>maximum_size) Fail("Written skins.cfg exceeds 4 MiB");
        WriteAtomic(Target(runtime_root,true),disk);return true;
    } catch (const std::exception& failure) { error=failure.what();return false; }
}
}
