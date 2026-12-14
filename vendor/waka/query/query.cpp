/* SPDX-License-Identifier: Apache-2.0 */
#include "waka/waka_query.h"
#include "waka/container.h"
#include "guard.h"
#include "dialect.h"
#include "Luau/Parser.h"
#include "Luau/Frontend.h"
#include "Luau/FileResolver.h"
#include "Luau/BuiltinDefinitions.h"
#include "Luau/TypeFunction.h"
#include "Luau/Error.h"
#include "Luau/Compiler.h"
#include "Luau/BytecodeBuilder.h"
#include <algorithm>
#include <map>
#include <set>
#include <memory>
#include <stdexcept>
#include <cstring>

namespace {
std::string quote(const std::string& s)
{
    const char* hex="0123456789abcdef";std::string out="\"";
    for(unsigned char c:s){
        if(c=='"'||c=='\\'){out+='\\';out+=char(c);}
        else if(c<32){out+="\\u00";out+=hex[c>>4];out+=hex[c&15];}
        else out+=char(c);
    }
    return out+'"';
}
std::string hash(const std::string& s)
{
    unsigned char d[32];waka_sha256(s.data(),s.size(),d);std::string out;
    for(unsigned char c:d){out+="0123456789abcdef"[c>>4];out+="0123456789abcdef"[c&15];}
    return out;
}
bool suffix(const std::string& s,const std::string& tail){return s.size()>=tail.size()&&s.compare(s.size()-tail.size(),tail.size(),tail)==0;}
bool utf8(const std::string& s);
std::string normalize(const std::string& input)
{
    if(input.empty()||input[0]=='/'||input.size()>1024||!utf8(input))return {};
    for(unsigned char c:input)if(c<32||c=='\\'||c==':'||c==127)return {};
    std::vector<std::string> parts;size_t begin=0;
    while(begin<=input.size()){
        size_t end=input.find('/',begin);if(end==std::string::npos)end=input.size();
        auto part=input.substr(begin,end-begin);
        if(part==".."){if(parts.empty())return {};parts.pop_back();}
        else if(!part.empty()&&part!=".")parts.push_back(part);
        begin=end+1;
    }
    std::string result;for(const auto& part:parts){if(!result.empty())result+='/';result+=part;}
    return result;
}
bool utf8(const std::string& s)
{
    for(size_t i=0;i<s.size();){
        unsigned char c=s[i++];if(c<128){if(!c)return false;continue;}
        unsigned need;uint32_t value,minimum;
        if(c>=0xc2&&c<=0xdf){need=1;value=c&31;minimum=0x80;}
        else if(c>=0xe0&&c<=0xef){need=2;value=c&15;minimum=0x800;}
        else if(c>=0xf0&&c<=0xf4){need=3;value=c&7;minimum=0x10000;}
        else return false;
        if(need>s.size()-i)return false;
        while(need--){c=s[i++];if((c&0xc0)!=0x80)return false;value=(value<<6)|(c&63);}
        if(value<minimum||value>0x10ffff||(value>=0xd800&&value<=0xdfff))return false;
    }
    return true;
}
struct Diagnostic {std::string code,rule,path,message,note;Luau::Location location;};
struct Source {
    std::string text;
    Luau::Allocator allocator;
    Luau::AstNameTable names{allocator};
    Luau::ParseResult parsed{};
    std::vector<std::pair<std::string,Luau::Location>> dependencies;
    bool packageMode=false;
};
struct Calls : Luau::AstVisitor {
    std::vector<Luau::AstExprCall*> requires;
    std::vector<Luau::AstExprGlobal*> refs;
    std::vector<Luau::AstExprGlobal*> reserved;
    bool visit(Luau::AstExprGlobal* n) override {
        if(n->name=="require")refs.push_back(n);
        if(n->name.value&&std::strncmp(n->name.value,"__waka_",7)==0)reserved.push_back(n);
        return true;
    }
    bool visit(Luau::AstExprCall* n) override {
        if(auto g=n->func->as<Luau::AstExprGlobal>();g&&g->name=="require")requires.push_back(n);
        return true;
    }
};
void put32(std::string& out,uint32_t value){for(unsigned i=0;i<4;++i)out+=char(value>>(8*i));}
void put64(std::string& out,uint64_t value){for(unsigned i=0;i<8;++i)out+=char(value>>(8*i));}

Luau::TypeFunctionReductionResult<Luau::TypeId> wakaFlatTypeFunction(
    Luau::TypeId,
    const std::vector<Luau::TypeId>& typeParams,
    const std::vector<Luau::TypePackId>& packParams,
    Luau::NotNull<Luau::TypeFunctionContext> ctx)
{
    if (typeParams.size() != 1 || !packParams.empty())
        return {std::nullopt, Luau::Reduction::Erroneous, {}, {}};
    Luau::TypeId root = Luau::follow(typeParams[0]);
    if (Luau::isPending(root, ctx->solver) && !Luau::is<Luau::TableType>(root) && !Luau::is<Luau::MetatableType>(root))
        return {std::nullopt, Luau::Reduction::MaybeOk, {root}, {}};

    Luau::TableType::Props props;
    std::set<Luau::TypeId> visited;
    std::vector<Luau::TypeId> blocked;
    std::function<void(Luau::TypeId)> merge = [&](Luau::TypeId ty) {
        ty = Luau::follow(ty);
        if (Luau::isPending(ty, ctx->solver) && !Luau::is<Luau::TableType>(ty) && !Luau::is<Luau::MetatableType>(ty)) {
            blocked.push_back(ty);
            return;
        }
        if (!visited.insert(ty).second) return;
        const Luau::TableType* tbl = nullptr;
        if (auto* mt = Luau::get<Luau::MetatableType>(ty)) {
            if (auto* mtTbl = Luau::get<Luau::TableType>(Luau::follow(mt->metatable))) {
                auto it = mtTbl->props.find("__index");
                if (it != mtTbl->props.end() && it->second.readTy) merge(*it->second.readTy);
            }
            tbl = Luau::get<Luau::TableType>(Luau::follow(mt->table));
        } else {
            tbl = Luau::get<Luau::TableType>(ty);
        }
        if (!tbl) return;
        for (const auto& [name, prop] : tbl->props) {
            if (prop.readTy) {
                Luau::TypeId rty = Luau::follow(*prop.readTy);
                if (Luau::isPending(rty, ctx->solver)) {
                    blocked.push_back(rty);
                    continue;
                }
                if (auto* ft = Luau::get<Luau::FunctionType>(rty)) {
                    auto [head, tail] = Luau::flatten(ft->argTypes);
                    if (!head.empty()) {
                        std::vector<Luau::TypeId> newHead = head;
                        newHead[0] = ctx->builtins->anyType;
                        Luau::TypePackId newArgs = ctx->arena->addTypePack(Luau::TypePack{std::move(newHead), tail});
                        Luau::FunctionType copyFn = *ft;
                        copyFn.argTypes = newArgs;
                        Luau::TypeId widened = ctx->arena->addType(std::move(copyFn));
                        props[name] = Luau::Property::readonly(widened);
                        continue;
                    }
                }
            }
            props[name] = prop;
        }
    };
    merge(root);
    if (!blocked.empty())
        return {std::nullopt, Luau::Reduction::MaybeOk, std::move(blocked), {}};
    Luau::TypeId out = ctx->arena->addType(Luau::TableType{std::move(props), std::nullopt, ctx->scope->level, Luau::TableState::Sealed});
    return {out, Luau::Reduction::MaybeOk, {}, {}};
}
const Luau::TypeFunction kWakaFlatFunc{"__waka_flat", wakaFlatTypeFunction};
}
struct WakaQuery {
    WakaFileProvider provider;
    std::map<std::string,std::string> aliases;
    std::map<std::string,std::unique_ptr<Source>> sources;
    std::map<std::string,unsigned> colors;
    std::vector<Diagnostic> diagnostics;
    std::vector<WakaQueryDiagnostic> views;
    std::string json,container;
    std::map<std::string,waka::dialect::Result> dialect;
    uint32_t flags=0;
    void error(const char* code,const char* rule,const std::string& path,Luau::Location location,const std::string& message,const char* note="")
    {diagnostics.push_back({code,rule,path,message,note,location});}
    bool probeReadable(const std::string& p)const
    {
        const char* b=nullptr;size_t len=0;
        return provider.read(provider.user,p.c_str(),&b,&len)==0;
    }
    std::string resolve(const std::string& from,const std::string& name)
    {
        if(name.empty())return {};
        if(name[0]=='@'){auto it=aliases.find(name);return it==aliases.end()?std::string():it->second;}
        if(name.compare(0,2,"./")&&name.compare(0,3,"../"))return {};
        size_t slash=from.rfind('/');std::string path=normalize((slash==std::string::npos?"":from.substr(0,slash+1))+name);
        if(path.empty())return {};
        if(suffix(path,".waka")||suffix(path,".luau")||suffix(path,".lua"))return path;
        if(isPackagePath(from)){
            for(const char* ext:{".luau","/init.luau",".lua","/init.lua",".waka"}){
                std::string cand=path+ext;
                if(probeReadable(cand))return cand;
            }
            return path+".luau";
        }
        for(const char* ext:{".waka",".luau","/init.luau",".lua","/init.lua"}){
            std::string cand=path+ext;
            if(probeReadable(cand))return cand;
        }
        return path+".waka";
    }
    bool isPackagePath(const std::string& path)const
    {return (flags&4)!=0||suffix(path,".luau")||suffix(path,".lua");}
    void load(const std::string& path,const std::string& from,Luau::Location loc,unsigned depth,bool fromPackage=false)
    {
        bool isDigest=suffix(path,".digest.waka");
        bool pkg=!isDigest&&(fromPackage||isPackagePath(path));
        if(fromPackage&&!(flags&4)&&suffix(path,".waka")&&!isDigest){error("W3002","W-S5.2-2",from,loc,"Package module cannot require a Waka dialect module");return;}
        if(colors[path]==1){
            if(pkg)return; /* Pure-Luau packages (e.g. react-reconciler) use function-body lazy requires */
            error("W3003","W-S5.2-3",from,loc,"Module cycle reaches "+path);return;
        }
        if(colors[path]==2)return;
        if(depth>64||sources.size()>=512){error("W3005","W-S5.2-4",from,loc,"Module graph limit exceeded");return;}
        colors[path]=1;
        const char* bytes=nullptr;size_t length=0;
        if(provider.read(provider.user,path.c_str(),&bytes,&length)||(!bytes&&length)){
            error("W3001","W-S5.2-1",from,loc,"Cannot read module "+path);colors[path]=2;return;
        }
        if(length>1024*1024){error("W3005","W-S5.2-4",path,{},"Source exceeds 1 MiB");colors[path]=2;return;}
        auto input=std::make_unique<Source>();input->text.assign(bytes?bytes:"",length);
        if(!utf8(input->text)){error("W1002","W-S4.1-2",path,{},"Source must be UTF-8 without NUL bytes");colors[path]=2;return;}
        input->packageMode=pkg;
        Luau::ParseOptions options;options.allowDeclarationSyntax=suffix(path,".digest.waka");
        options.wakaSyntax=!pkg;
        input->parsed=Luau::Parser::parse(input->text.data(),input->text.size(),input->names,input->allocator,options);
        for(const auto& e:input->parsed.errors)error("W1001","W-S4.1-1",path,e.getLocation(),e.getMessage());
        auto* source=input.get();sources[path]=std::move(input);
        if(source->parsed.errors.empty()&&source->parsed.root){
            Calls calls;source->parsed.root->visit(&calls);std::set<Luau::AstExpr*> direct;
            if(pkg)for(auto* ref:calls.reserved)
                error("W4008","W-S5.1-3",path,ref->location,"The __waka_ namespace is reserved");
            for(auto* call:calls.requires){
                direct.insert(call->func);
                auto literal=call->args.size==1?call->args.data[0]->as<Luau::AstExprConstantString>():nullptr;
                if(!literal){error("W3004","W-S5.2-2",path,call->location,"require expects one literal string");continue;}
                std::string name(literal->value.data,literal->value.size);std::string target=resolve(path,name);
                if(target.empty()){error("W3002","W-S5.2-2",path,call->location,"Unknown alias or invalid module path");continue;}
                source->dependencies.push_back({target,call->location});
            }
            for(auto* ref:calls.refs)if(!direct.count(ref))error("W3004","W-S5.2-2",path,ref->location,"require cannot be aliased or passed as a value");
            for(const auto& dep:source->dependencies)load(dep.first,path,dep.second,depth+1,pkg);
        }
        colors[path]=2;
    }
    std::string position(Luau::Position p)const
    {return "{\"line\":"+std::to_string(p.line)+",\"column\":"+std::to_string(p.column)+"}";}
    void serialize()
    {
        std::sort(diagnostics.begin(),diagnostics.end(),[](const auto& a,const auto& b){
            return std::tie(a.path,a.location.begin.line,a.location.begin.column,a.code,a.message)<std::tie(b.path,b.location.begin.line,b.location.begin.column,b.code,b.message);
        });
        json="{\"schema_version\":1,\"diagnostics\":[";bool comma=false;
        for(const auto& e:diagnostics){
            if(comma)json+=',';comma=true;
            std::string notes=e.note.empty()?"[]":("["+quote(e.note)+"]");
            json+="{\"code\":"+quote(e.code)+",\"rule\":"+quote(e.rule)+",\"severity\":\"error\",\"span\":{\"path\":"+quote(e.path)+",\"start\":"+position(e.location.begin)+",\"end\":"+position(e.location.end)+"},\"message\":"+quote(e.message)+",\"notes\":"+notes+",\"related\":[],\"fixes\":[]}";
        }
        json+="]}";
    }
    struct Files : Luau::NullFileResolver {
        WakaQuery& query;
        explicit Files(WakaQuery& q):query(q){}
        std::optional<Luau::SourceCode> readSource(const Luau::ModuleName& name) override {
            auto it=query.sources.find(name);if(it==query.sources.end())return std::nullopt;
            return Luau::SourceCode{it->second->text,Luau::SourceCode::Module};
        }
        std::optional<Luau::ModuleInfo> resolveModule(const Luau::ModuleInfo* context,Luau::AstExpr* expression,const Luau::TypeCheckLimits&) override {
            if(!context)return std::nullopt;
            auto* literal=expression->as<Luau::AstExprConstantString>();if(!literal)return std::nullopt;
            auto path=query.resolve(context->name,std::string(literal->value.data,literal->value.size));
            if(!query.sources.count(path))return std::nullopt;
            return Luau::ModuleInfo{path};
        }
    };
    struct Config : Luau::ConfigResolver {
        const WakaQuery& query;
        Luau::Config normal,digest,package;
        explicit Config(const WakaQuery& q):query(q){
            normal.mode=Luau::Mode::Strict;normal.parseOptions.wakaSyntax=true;
            digest=normal;digest.parseOptions.allowDeclarationSyntax=true;
            package.mode=Luau::Mode::Nonstrict;package.parseOptions.wakaSyntax=false;
        }
        const Luau::Config& getConfig(const Luau::ModuleName& path,const Luau::TypeCheckLimits&)const override
        {
            if(suffix(path,".digest.waka"))return digest;
            auto it=query.sources.find(path);
            if(it!=query.sources.end()&&it->second->packageMode)return package;
            if(query.isPackagePath(path))return package;
            return normal;
        }
    };
    void pack(const std::string& entry,const std::string& code)
    {
        std::string head;put32(head,1);put32(head,3);put32(head,14);put32(head,14);put32(head,1);
        unsigned char digest[32];waka_sha256(entry.data(),entry.size(),digest);head.append((const char*)digest,32);
        const auto& source=sources.at(entry)->text;waka_sha256(source.data(),source.size(),digest);head.append((const char*)digest,32);
        uint32_t outFlags=flags|(sources.at(entry)->packageMode?4u:0u);
        put32(head,outFlags);std::string compiler="fude-0.0.1-dev";compiler.resize(16,'\0');head+=compiler;
        std::string deps="[";bool comma=false;
        for(const auto& item:sources){if(item.first==entry)continue;if(comma)deps+=',';comma=true;deps+="{\"path\":"+quote(item.first)+",\"sha256\":"+quote(hash(item.second->text))+"}";}
        deps+=']';
        const auto* d=dialect.count(entry)?&dialect.at(entry):nullptr;
        std::vector<std::pair<std::string,std::string>> chunks={{"HEAD",head},{"CODE",code},{"SCHM",d?d->schemas:"[]"}};
        if(!(flags&1))chunks.push_back({"META",d?d->metadata:"[]"});
        chunks.push_back({"EFFX",d?d->effects:"[]"});
        if(!(flags&2))chunks.push_back({"DBUG","{\"version\":1,\"path\":"+quote(entry)+",\"source_sha256\":"+quote(hash(source))+",\"mappings\":"+(d?d->mappings:"[]")+"}"});
        chunks.push_back({"DEPS",deps});
        if(!(flags&2))chunks.push_back({"FNHS",d?d->fnhs:"[]"});
        container="SAGEWAK1";put32(container,1);put32(container,uint32_t(chunks.size()));
        size_t offset=16+chunks.size()*24;
        for(const auto& chunk:chunks){container+=chunk.first;put32(container,0);put64(container,offset);put64(container,chunk.second.size());offset+=chunk.second.size();}
        for(const auto& chunk:chunks)container+=chunk.second;
    }
    int run(const char* path,uint32_t build_flags,bool build,WakaQueryResult* result)
    {
        *result={};diagnostics.clear();sources.clear();colors.clear();container.clear();json.clear();dialect.clear();flags=build_flags;
        std::string entry=path?normalize(path):"";
        if(entry.empty()||flags&~7u){error("W3002","W-S5.2-2",entry,{},"Invalid virtual entry path or build flags");serialize();finish(result);return 2;}
        load(entry,entry,{},0,false);
        if(diagnostics.empty()&&!(flags&4)){
            std::vector<waka::dialect::Module> modules;
            for(const auto& source:sources)modules.push_back({source.first,source.second->parsed.root,source.second->packageMode,&source.second->text});
            dialect=waka::dialect::analyze(modules,[&](const auto& from,const auto& name){return resolve(from,name);});
            for(const auto& module:dialect)for(const auto& issue:module.second.issues)
                error(issue.code.c_str(),issue.rule.c_str(),module.first,issue.location,issue.message,issue.note.c_str());
        }
        if(diagnostics.empty()){
            Files files(*this);Config config(*this);
            bool useOldSolver=(flags&4)&&!suffix(entry,".digest.waka");
            Luau::Frontend frontend(useOldSolver?Luau::SolverMode::Old:Luau::SolverMode::New,&files,&config);
            Luau::registerBuiltinGlobals(frontend,frontend.globals);
            for(const char* excluded:{"io","os","debug","loadstring","getfenv","setfenv","_G"})
                frontend.globals.globalScope->bindings.erase(frontend.globals.globalNames.names->getOrAdd(excluded));
            if(!(flags&4)){
                {
                    Luau::TypeId gt = frontend.globals.globalTypes.addType(Luau::GenericType{"T", Luau::Polarity::Negative});
                    Luau::GenericTypeDefinition gd{gt};
                    frontend.globals.globalScope->exportedTypeBindings["__waka_flat"] =
                        Luau::TypeFun{{gd}, frontend.globals.globalTypes.addType(Luau::TypeFunctionInstanceType{Luau::NotNull{&kWakaFlatFunc}, {gt}, {}})};
                }
                const char* declarations=
                    "declare __waka_try: <A..., R...>((A...) -> R..., A...) -> (boolean, R...)\n"
                    "declare __waka_sync: ({(...any) -> ...any}, ...any) -> ()\n"
                    "declare __waka_race: ({(...any) -> ...any}, ...any) -> ()\n"
                    "declare __waka_rush: ({(...any) -> ...any}, ...any) -> ()\n"
                    "declare __waka_branch: ((...any) -> ...any, ...any) -> ()\n"
                    "declare __waka_defer: (any, (...any) -> ...any, ...any) -> ()\n"
                    "declare __waka_scope_run: <A..., R...>((A...) -> R..., A...) -> R...\n"
                    "declare __waka_scope_enter: () -> any\n"
                    "declare __waka_scope_exit: <R...>(any, R...) -> R...\n"
                    "declare __waka_component: (<T>(T, string) -> T) & (<T, B>(T, string, B) -> setmetatable<T, { __index: __waka_flat<B> }>)\n"
                    "declare __waka_field: <T>(T, boolean, ...any) -> T\n"
                    "declare fail: () -> never\n"
                    "export type WakaMap = {\n"
                    "    set: (WakaMap, any, any) -> (),\n"
                    "    get: (WakaMap, any) -> any,\n"
                    "    has: (WakaMap, any) -> boolean,\n"
                    "    delete: (WakaMap, any) -> boolean,\n"
                    "    len: (WakaMap) -> number,\n"
                    "    keys: (WakaMap) -> {any},\n"
                    "    clear: (WakaMap) -> (),\n"
                    "}\n"
                    "export type WakaArray = {\n"
                    "    push: (WakaArray, any) -> (),\n"
                    "    pop: (WakaArray) -> any,\n"
                    "    get: (WakaArray, number) -> any,\n"
                    "    set: (WakaArray, number, any) -> (),\n"
                    "    insert: (WakaArray, number, any) -> (),\n"
                    "    remove: (WakaArray, number) -> any,\n"
                    "    len: (WakaArray) -> number,\n"
                    "    clear: (WakaArray) -> (),\n"
                    "}\n"
                    "declare waka: { Map: { new: () -> WakaMap }, Array: { new: () -> WakaArray }, is_a: (any, any) -> boolean }\n";
                if(!frontend.loadDefinitionFile(frontend.globals,frontend.globals.globalScope,declarations,"waka-runtime-v1",false).success)
                    throw std::runtime_error("Invalid runtime type declarations");
            } else {
                /* Sandboxed deterministic package-mode shim declarations (U0, DR-W-0014/DR-W-0015).
                 * Never declares io, os.execute, loadstring, getfenv, or setfenv. */
                const char* pkgDecls=
                    "declare os: { clock: () -> number }\n"
                    "declare debug: { info: (...any) -> ...any, traceback: (...any) -> string, profilebegin: (string) -> (), profileend: () -> () }\n"
                    "declare task: { defer: (...any) -> any, delay: (number, ...any) -> any, spawn: (...any) -> any, cancel: (any) -> (), spawn_fiber: (...any) -> number, cancel_fiber: (number) -> () }\n"
                    "declare warn: (...any) -> ()\n"
                    "declare _G: { [string]: any }\n";
                if(!frontend.loadDefinitionFile(frontend.globals,frontend.globals.globalScope,pkgDecls,"waka-package-shims-v1",false).success)
                    throw std::runtime_error("Invalid package shim declarations");
            }
            Luau::freeze(frontend.globals.globalTypes);
            const auto checked=frontend.check(entry);
            for(const auto& e:checked.errors)error("W2001","W-S4.1-3",e.moduleName.empty()?entry:e.moduleName,e.location,Luau::toString(e));
            for(const auto& timeout:checked.timeoutHits)error("W9002","W-S5.2-4",timeout,{},"Analysis complexity limit exceeded");
            if(build&&diagnostics.empty()){
                const auto* source=frontend.getSourceModule(entry);
                if(!source||!source->root)throw std::runtime_error("Missing parsed module");
                Luau::ParseResult parsed{};parsed.root=source->root;
                Luau::CompileOptions options;options.optimizationLevel=1;options.debugLevel=(flags&2)?0:2;
                Luau::BytecodeBuilder bytecode;
                try {Luau::compileOrThrow(bytecode,parsed,*source->names,options);pack(entry,bytecode.getBytecode());}
                catch(const Luau::CompileError& e){error("W1003","W-S5.1-1",entry,e.getLocation(),e.what());}
            }
        }
        serialize();finish(result);return diagnostics.empty()?0:1;
    }
    void finish(WakaQueryResult* result)
    {
        views.clear();
        for(const auto& d:diagnostics)views.push_back({d.code.c_str(),d.rule.c_str(),d.path.c_str(),d.message.c_str(),d.location.begin.line,d.location.begin.column,d.location.end.line,d.location.end.column});
        result->diagnostics_json=json.c_str();result->diagnostics_size=json.size();
        result->container=container.empty()?nullptr:(const unsigned char*)container.data();result->container_size=container.size();
        result->diagnostics=views.data();result->diagnostic_count=views.size();
    }
};
extern "C" WAKA_API WakaQuery* waka_query_create(const WakaFileProvider* provider,const WakaQueryConfig* config,WakaDiagnostic* d)
{
    WakaQuery* query=nullptr;
    waka::guard(d,[&]{
        if(!provider||provider->abi_version!=1||provider->struct_size<sizeof(*provider)||!provider->read||
           (config&&(config->abi_version!=1||config->struct_size<sizeof(*config))))return waka::diagnostic(d,2,"Invalid query/provider ABI");
        auto session=std::make_unique<WakaQuery>();session->provider=*provider;
        if(config){
            const char* paths[]={config->sage_digest,config->assets_digest,config->game_digest};const char* aliases[]={"@sage","@assets","@game"};
            for(unsigned i=0;i<3;++i)if(paths[i]){auto path=normalize(paths[i]);if(path.empty())return waka::diagnostic(d,2,"Invalid digest path");session->aliases[aliases[i]]=path;}
        }
        query=session.release();return waka::diagnostic(d,0,"");
    });return query;
}
extern "C" WAKA_API void waka_query_destroy(WakaQuery* query){delete query;}
extern "C" WAKA_API int waka_query_add_alias(WakaQuery* query,const char* alias,const char* virtual_path,WakaDiagnostic* d)
{
    int status=3;
    waka::guard(d,[&]{
        if(!query||!alias||alias[0]!='@'||!virtual_path||!virtual_path[0]){status=2;return waka::diagnostic(d,2,"Invalid alias arguments");}
        auto norm=normalize(virtual_path);
        if(norm.empty()){status=2;return waka::diagnostic(d,2,"Invalid alias virtual path");}
        query->aliases[alias]=norm;
        status=0;
        return waka::diagnostic(d,0,"");
    });
    return status;
}
namespace {
int request(WakaQuery* query,const char* path,uint32_t flags,bool build,WakaQueryResult* result,WakaDiagnostic* d)
{
    if(result)*result={};
    if(!query||!result)return waka::diagnostic(d,2,"Invalid query request");
    try {int status=query->run(path,flags,build,result);waka::diagnostic(d,status,"");return status;}
    catch(const std::exception&){*result={};return waka::diagnostic(d,3,"Internal compiler exception");}
    catch(...){*result={};return waka::diagnostic(d,3,"Unknown compiler exception");}
}
}
extern "C" WAKA_API int waka_query_check(WakaQuery* q,const char* path,uint32_t flags,WakaQueryResult* result,WakaDiagnostic* d){return request(q,path,flags,false,result,d);}
extern "C" WAKA_API int waka_query_build(WakaQuery* q,const char* path,uint32_t flags,WakaQueryResult* result,WakaDiagnostic* d){return request(q,path,flags,true,result,d);}
