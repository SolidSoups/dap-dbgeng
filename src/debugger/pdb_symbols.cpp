#include "debugger/pdb_symbols.h"

#include <dia2.h>

#include <cvconst.h>
#include <fmt/format.h>
#include <spdlog/spdlog.h>

namespace dap_dbgeng::debugger
{
namespace
{
using kind_t = pdb_type::kind_t;

template <class T> class com
{
  public:
    com() = default;
    com(const com &other) : ptr_(other.ptr_)
    {
        if (ptr_ != nullptr)
        {
            ptr_->AddRef();
        }
    }
    com &operator=(com other)
    {
        std::swap(ptr_, other.ptr_);
        return *this;
    }
    ~com()
    {
        if (ptr_ != nullptr)
        {
            ptr_->Release();
        }
    }
    T **put()
    {
        *this = com();
        return &ptr_;
    }
    T *get() const
    {
        return ptr_;
    }
    T *operator->() const
    {
        return ptr_;
    }
    explicit operator bool() const
    {
        return ptr_ != nullptr;
    }

  private:
    T *ptr_ = nullptr;
};
using symbol = com<IDiaSymbol>;

std::string narrow(const wchar_t *text)
{
    const int length = ::WideCharToMultiByte(CP_UTF8, 0, text, -1, nullptr, 0, nullptr, nullptr);
    if (length <= 1)
    {
        return {};
    }
    std::string out(static_cast<std::size_t>(length - 1), '\0');
    ::WideCharToMultiByte(CP_UTF8, 0, text, -1, out.data(), length, nullptr, nullptr);
    return out;
}

std::wstring widen(const std::string &text)
{
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring out(static_cast<std::size_t>(length > 0 ? length - 1 : 0), L'\0');
    if (!out.empty())
    {
        ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), length);
    }
    return out;
}

std::string name_of(IDiaSymbol *s)
{
    BSTR raw = nullptr;
    if (s->get_name(&raw) != S_OK || raw == nullptr)
    {
        return {};
    }
    std::string out = narrow(raw);
    ::SysFreeString(raw);
    return out;
}

DWORD tag_of(IDiaSymbol *s)
{
    DWORD tag = SymTagNull;
    (void)s->get_symTag(&tag);
    return tag;
}

template <class F> void each(IDiaSymbol *parent, enum SymTagEnum tag, const std::string &name, F visit)
{
    com<IDiaEnumSymbols> found;
    const std::wstring wide = widen(name);
    if (FAILED(parent->findChildrenEx(tag, name.empty() ? nullptr : wide.c_str(),
                                      name.empty() ? nsNone : nsfCaseSensitive, found.put())) ||
        !found)
    {
        return;
    }
    for (;;)
    {
        symbol s;
        ULONG count = 0;
        if (FAILED(found->Next(1, s.put(), &count)) || count != 1)
        {
            return;
        }
        if (visit(s.get()))
        {
            return;
        }
    }
}

std::string lower(std::string text)
{
    for (char &c : text)
    {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    return text;
}

std::string file_name(const std::string &path)
{
    const std::size_t slash = path.find_last_of("\\/");
    return slash == std::string::npos ? path : path.substr(slash + 1);
}

std::string last_part(const std::string &qualified)
{
    int depth = 0;
    for (std::size_t i = qualified.size(); i-- > 1;)
    {
        depth += qualified[i] == '>' ? 1 : (qualified[i] == '<' ? -1 : 0);
        if (depth == 0 && qualified[i] == ':' && qualified[i - 1] == ':')
        {
            return qualified.substr(i + 1);
        }
    }
    return qualified;
}

std::string signature(const pdb_function &f)
{
    std::string out;
    for (const pdb_type &p : f.parameters)
    {
        out += p.text() + ",";
    }
    return out + (f.is_const ? ") const" : ")") + (f.is_variadic ? "..." : "");
}

struct opened_pdb
{
    GUID guid{};
    DWORD age = 0;
    std::string error; // why there are no symbols
    com<IDiaDataSource> source;
    com<IDiaSession> session;
    symbol global;
    std::vector<std::string> imports; // lower-case file names
};
} // namespace

std::string pdb_type::text() const
{
    const std::string prefix = is_const ? "const " : "";
    switch (kind)
    {
    case kind_t::pointer:
        return (target ? target->text() : "?") + "*" + (is_const ? " const" : "");
    case kind_t::reference:
        return (target ? target->text() : "?") + "&";
    case kind_t::nothing:
        return prefix + "void";
    case kind_t::other:
        return name.empty() ? "an unsupported type" : prefix + name;
    default:
        return prefix + name;
    }
}

bool pdb_type::same_as(const pdb_type &other) const
{
    if (kind != other.kind || size != other.size)
    {
        return false;
    }
    if (kind == kind_t::pointer || kind == kind_t::reference)
    {
        return target && other.target && target->same_as(*other.target);
    }
    return kind != kind_t::other && name == other.name;
}

std::string pdb_function::text() const
{
    std::string list;
    for (const pdb_type &p : parameters)
    {
        list += (list.empty() ? "" : ", ") + p.text();
    }
    return (class_name.empty() ? "" : class_name + "::") + name + "(" + list + (is_const ? ") const" : ")");
}

struct pdb_symbols::state
{
    memory_reader read;
    module_lister list_modules;
    std::atomic<bool> stale{true};
    std::vector<module_info> modules;
    std::map<std::uint64_t, std::unique_ptr<opened_pdb>> pdbs;
    std::map<std::string, std::vector<pdb_function>> functions; // results by "module|class|name"
    std::map<std::uint64_t, pdb_scope> scopes;                  // by address
    HMODULE dia = nullptr;
    std::string dia_error;
    bool dia_tried = false;

    void load_dia()
    {
        if (dia_tried)
        {
            return;
        }
        dia_tried = true;
        std::wstring path(32768, L'\0');
        path.resize(::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size())));
        path = path.substr(0, path.find_last_of(L'\\') + 1) + L"msdia140.dll";
        dia = ::LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32 | LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR);
        if (dia == nullptr)
        {
            dia_error = "msdia140.dll is missing next to the adapter, build it again";
            spdlog::warn("{} (error {})", dia_error, ::GetLastError());
        }
    }

    com<IDiaDataSource> new_source()
    {
        com<IDiaDataSource> source;
        using get_class_object = HRESULT(STDAPICALLTYPE *)(REFCLSID, REFIID, LPVOID *);
        const auto get = reinterpret_cast<get_class_object>(
            reinterpret_cast<void *>(::GetProcAddress(dia, "DllGetClassObject")));
        com<IClassFactory> factory;
        if (get != nullptr &&
            SUCCEEDED(get(__uuidof(DiaSource), __uuidof(IClassFactory), reinterpret_cast<void **>(factory.put()))))
        {
            (void)factory->CreateInstance(nullptr, __uuidof(IDiaDataSource), reinterpret_cast<void **>(source.put()));
        }
        return source;
    }

    void refresh()
    {
        if (!stale.exchange(false))
        {
            return;
        }
        modules = list_modules();
        functions.clear();
        scopes.clear();
        // A module that went away may be replaced by another one at its address.
        for (auto it = pdbs.begin(); it != pdbs.end();)
        {
            GUID guid{};
            DWORD age = 0;
            std::string path;
            std::vector<std::string> imports;
            const bool same = read_identity(it->first, guid, age, path, imports) &&
                              ::IsEqualGUID(guid, it->second->guid) && age == it->second->age;
            it = same ? std::next(it) : pdbs.erase(it);
        }
    }

    const module_info *module_of(std::uint64_t address)
    {
        for (const module_info &m : modules)
        {
            if (address >= m.base && address < m.base + m.size)
            {
                return &m;
            }
        }
        return nullptr;
    }

    template <class T> bool read_value(std::uint64_t address, T &value)
    {
        const std::vector<unsigned char> bytes = read(address, sizeof(T));
        if (bytes.size() != sizeof(T))
        {
            return false;
        }
        std::memcpy(&value, bytes.data(), sizeof(T));
        return true;
    }

    std::string read_text(std::uint64_t address)
    {
        std::string out;
        for (;;)
        {
            const std::vector<unsigned char> bytes = read(address + out.size(), 64);
            for (const unsigned char c : bytes)
            {
                if (c == 0)
                {
                    return out;
                }
                out += static_cast<char>(c);
            }
            if (bytes.size() < 64 || out.size() > 4096)
            {
                return out;
            }
        }
    }

    // The PDB's identity and the imported modules, from the image in memory.
    bool read_identity(std::uint64_t base, GUID &guid, DWORD &age, std::string &path, std::vector<std::string> &imports)
    {
        IMAGE_DOS_HEADER dos{};
        IMAGE_NT_HEADERS64 nt{};
        if (!read_value(base, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE || !read_value(base + dos.e_lfanew, nt) ||
            nt.Signature != IMAGE_NT_SIGNATURE || nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC)
        {
            return false;
        }
        const auto &directories = nt.OptionalHeader.DataDirectory;
        if (const DWORD at = directories[IMAGE_DIRECTORY_ENTRY_IMPORT].VirtualAddress)
        {
            IMAGE_IMPORT_DESCRIPTOR entry{};
            for (std::uint64_t p = base + at; read_value(p, entry) && entry.Name != 0; p += sizeof(entry))
            {
                imports.push_back(lower(read_text(base + entry.Name)));
            }
        }
        if (const DWORD at = directories[IMAGE_DIRECTORY_ENTRY_DELAY_IMPORT].VirtualAddress)
        {
            IMAGE_DELAYLOAD_DESCRIPTOR entry{};
            for (std::uint64_t p = base + at; read_value(p, entry) && entry.DllNameRVA != 0; p += sizeof(entry))
            {
                imports.push_back(lower(read_text(base + entry.DllNameRVA)));
            }
        }
        const auto &debug = directories[IMAGE_DIRECTORY_ENTRY_DEBUG];
        for (DWORD i = 0; i < debug.Size / sizeof(IMAGE_DEBUG_DIRECTORY); ++i)
        {
            IMAGE_DEBUG_DIRECTORY entry{};
            struct
            {
                DWORD magic;
                GUID guid;
                DWORD age;
            } info{};
            if (read_value(base + debug.VirtualAddress + i * sizeof(entry), entry) &&
                entry.Type == IMAGE_DEBUG_TYPE_CODEVIEW && read_value(base + entry.AddressOfRawData, info) &&
                info.magic == 0x53445352) // "RSDS"
            {
                guid = info.guid;
                age = info.age;
                path = read_text(base + entry.AddressOfRawData + sizeof(info));
                return true;
            }
        }
        return false;
    }

    // Never null; `error` says why there are no symbols.
    opened_pdb &open(std::uint64_t base)
    {
        auto &slot = pdbs[base];
        if (slot)
        {
            return *slot;
        }
        slot = std::make_unique<opened_pdb>();
        opened_pdb &pdb = *slot;
        load_dia();
        if (dia == nullptr)
        {
            pdb.error = dia_error;
            return pdb;
        }
        const module_info *module = module_of(base);
        const std::string image = module != nullptr ? module->image_path : "";
        const std::string label = image.empty() ? "this module" : file_name(image);
        std::string recorded;
        if (!read_identity(base, pdb.guid, pdb.age, recorded, pdb.imports))
        {
            pdb.error = label + " has no symbols";
            return pdb;
        }
        const std::string beside = image.substr(0, image.size() - file_name(image).size()) + file_name(recorded);
        const auto started = std::chrono::steady_clock::now();
        HRESULT last = E_FAIL;
        for (const std::string &path : {recorded, beside})
        {
            com<IDiaDataSource> source = new_source();
            if (!source)
            {
                break;
            }
            const HRESULT hr = source->loadAndValidateDataFromPdb(widen(path).c_str(), &pdb.guid, 0, pdb.age);
            if (SUCCEEDED(hr) && SUCCEEDED(source->openSession(pdb.session.put())) &&
                SUCCEEDED(pdb.session->put_loadAddress(base)) &&
                SUCCEEDED(pdb.session->get_globalScope(pdb.global.put())))
            {
                pdb.source = source;
                spdlog::info("symbols for calls: {} opened in {} ms", path,
                             std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                                                   started)
                                 .count());
                return pdb;
            }
            if (last != E_PDB_INVALID_SIG && last != E_PDB_INVALID_AGE)
            {
                last = hr;
            }
        }
        pdb.global = {};
        pdb.error = last == E_PDB_INVALID_SIG || last == E_PDB_INVALID_AGE ? "the PDB doesn't match " + label
                                                                          : label + " has no PDB";
        spdlog::info("symbols for calls: {} ({:#x})", pdb.error, static_cast<unsigned long>(last));
        return pdb;
    }

    IDiaSymbol *global(std::uint64_t module)
    {
        opened_pdb &pdb = open(module);
        if (!pdb.global)
        {
            throw std::runtime_error(pdb.error);
        }
        return pdb.global.get();
    }

    pdb_type describe(IDiaSymbol *type, std::uint64_t module)
    {
        pdb_type out;
        out.module = module;
        if (type == nullptr)
        {
            return out;
        }
        BOOL flag = FALSE;
        ULONGLONG length = 0;
        (void)type->get_length(&length);
        out.size = static_cast<std::uint32_t>(length);
        out.is_const = type->get_constType(&flag) == S_OK && flag != FALSE;
        symbol target;
        DWORD base = btNoType;
        switch (tag_of(type))
        {
        case SymTagUDT:
            out.kind = kind_t::record;
            out.name = name_of(type);
            break;
        case SymTagEnum:
            out.kind = kind_t::enumeration;
            out.name = name_of(type);
            (void)type->get_baseType(&base);
            out.is_signed = base == btInt || base == btLong || base == btChar;
            break;
        case SymTagTypedef:
            (void)type->get_type(target.put());
            return describe(target.get(), module);
        case SymTagPointerType: {
            (void)type->get_type(target.put());
            BOOL data = FALSE;
            BOOL function = FALSE;
            (void)type->get_isPointerToDataMember(&data);
            (void)type->get_isPointerToMemberFunction(&function);
            if (data != FALSE || function != FALSE || !target)
            {
                break;
            }
            BOOL lvalue = FALSE;
            BOOL rvalue = FALSE;
            (void)type->get_reference(&lvalue);
            (void)type->get_RValueReference(&rvalue);
            out.target = std::make_shared<pdb_type>(describe(target.get(), module));
            if (rvalue != FALSE)
            {
                out.name = out.target->text() + "&&"; // binding a variable to it would move from it
                break;
            }
            out.kind = lvalue != FALSE ? kind_t::reference : kind_t::pointer;
            break;
        }
        case SymTagBaseType:
            (void)type->get_baseType(&base);
            describe_base(base, out);
            break;
        default:
            break;
        }
        return out;
    }

    static void describe_base(DWORD base, pdb_type &out)
    {
        const std::string bits = std::to_string(out.size * 8);
        const auto integer = [&](std::string name, bool is_signed) {
            out.kind = kind_t::integer;
            out.name = std::move(name);
            out.is_signed = is_signed;
        };
        switch (base)
        {
        case btVoid:
            out.kind = kind_t::nothing;
            break;
        case btBool:
            out.kind = out.size == 1 ? kind_t::boolean : kind_t::other;
            out.name = "bool";
            break;
        case btChar:
            integer("char", true);
            break;
        case btWChar:
            integer("wchar_t", false);
            break;
        case btChar8:
        case btChar16:
        case btChar32:
            integer("char" + bits + "_t", false);
            break;
        case btInt:
            integer(out.size == 4 ? "int" : "int" + bits, true);
            break;
        case btUInt:
            integer(out.size == 4 ? "unsigned int" : "uint" + bits, false);
            break;
        case btLong:
            integer("long", true);
            break;
        case btULong:
            integer("unsigned long", false);
            break;
        case btFloat:
            out.kind = out.size == 4 || out.size == 8 ? kind_t::floating : kind_t::other;
            out.name = out.size == 4 ? "float" : "double";
            break;
        default:
            break;
        }
    }

    // A record by name: the complete one, not a forward declaration.
    symbol record(std::uint64_t module, const std::string &name)
    {
        symbol best;
        ULONGLONG best_length = 0;
        each(global(module), SymTagUDT, name, [&](IDiaSymbol *s) {
            ULONGLONG length = 0;
            (void)s->get_length(&length);
            if (!best || length > best_length)
            {
                s->AddRef();
                *best.put() = s;
                best_length = length;
            }
            return false;
        });
        return best_length != 0 ? best : symbol();
    }

    // Two modules built from different versions of a class must not mix.
    bool has_same_size(std::uint64_t a, std::uint64_t b, const std::string &name)
    {
        ULONGLONG lengths[2] = {};
        for (const int i : {0, 1})
        {
            if (const symbol cls = record(i == 0 ? a : b, name))
            {
                (void)cls->get_length(&lengths[i]);
            }
        }
        return lengths[0] == 0 || lengths[1] == 0 || lengths[0] == lengths[1];
    }

    pdb_function describe_function(IDiaSymbol *s, std::uint64_t module)
    {
        pdb_function f;
        f.module = module;
        f.name = last_part(name_of(s));
        DWORD rva = 0;
        (void)s->get_relativeVirtualAddress(&rva);
        f.address = rva != 0 ? module + rva : 0;
        symbol parent;
        (void)s->get_classParent(parent.put());
        f.class_name = parent ? name_of(parent.get()) : "";
        BOOL flag = FALSE;
        f.is_virtual = s->get_virtual(&flag) == S_OK && flag != FALSE;

        symbol type;
        (void)s->get_type(type.put());
        if (!type || tag_of(type.get()) != SymTagFunctionType)
        {
            f.is_supported = false;
            return f;
        }
        symbol returns;
        (void)type->get_type(returns.put());
        f.returns = describe(returns.get(), module);
        symbol object;
        (void)type->get_objectPointerType(object.put());
        f.is_static = !f.class_name.empty() && !object;
        if (object)
        {
            const pdb_type pointer = describe(object.get(), module);
            f.is_const = pointer.target && pointer.target->is_const;
        }
        DWORD convention = 0;
        (void)type->get_callingConvention(&convention);
        f.is_supported = convention == CV_CALL_NEAR_C || convention == CV_CALL_THISCALL ||
                         convention == CV_CALL_NEAR_STD || convention == CV_CALL_NEAR_FAST;
        each(type.get(), SymTagFunctionArgType, "", [&](IDiaSymbol *argument) {
            symbol t;
            (void)argument->get_type(t.put());
            DWORD base = ~0u;
            if (!t || (tag_of(t.get()) == SymTagBaseType && t->get_baseType(&base) == S_OK && base == btNoType))
            {
                f.is_variadic = true;
                return false;
            }
            f.parameters.push_back(describe(t.get(), module));
            return false;
        });
        if (f.parameters.size() == 1 && f.parameters[0].kind == kind_t::nothing)
        {
            f.parameters.clear(); // (void)
        }
        return f;
    }

    // Calls visit(base record, offset). Virtual bases have no fixed offset: throws.
    template <class F> void bases(IDiaSymbol *cls, F visit)
    {
        each(cls, SymTagBaseClass, "", [&](IDiaSymbol *b) {
            BOOL is_virtual = FALSE;
            (void)b->get_virtualBaseClass(&is_virtual);
            if (is_virtual != FALSE)
            {
                throw std::runtime_error(name_of(cls) + " has a virtual base class");
            }
            LONG offset = 0;
            (void)b->get_offset(&offset);
            symbol type;
            (void)b->get_type(type.put());
            if (type)
            {
                visit(type.get(), offset);
            }
            return false;
        });
    }

    // The overloads named `name` in the first class that has any, C++'s hiding rule.
    std::vector<std::pair<symbol, std::int64_t>> declarations(IDiaSymbol *cls, const std::string &name,
                                                              std::int64_t offset)
    {
        std::vector<std::pair<symbol, std::int64_t>> out;
        each(cls, SymTagFunction, name, [&](IDiaSymbol *s) {
            s->AddRef();
            symbol held;
            *held.put() = s;
            out.emplace_back(held, offset);
            return false;
        });
        bool hidden = !out.empty();
        if (!hidden)
        {
            each(cls, SymTagData, name, [&](IDiaSymbol *) { return hidden = true; });
        }
        if (hidden)
        {
            return out;
        }
        bases(cls, [&](IDiaSymbol *base, std::int64_t at) {
            auto found = declarations(base, name, offset + at);
            if (!found.empty() && !out.empty())
            {
                throw std::runtime_error(name + " is ambiguous: two base classes have it");
            }
            if (!found.empty())
            {
                out = std::move(found);
            }
        });
        return out;
    }

    // The base that introduced a virtual function: its offset, slot and return type.
    bool find_slot(IDiaSymbol *cls, std::int64_t offset, pdb_function &f)
    {
        bool found = false;
        each(cls, SymTagFunction, f.name, [&](IDiaSymbol *s) {
            BOOL intro = FALSE;
            DWORD slot = 0;
            if (s->get_intro(&intro) == S_OK && intro != FALSE)
            {
                const pdb_function declared = describe_function(s, f.module);
                if (signature(declared) == signature(f) && s->get_virtualBaseOffset(&slot) == S_OK)
                {
                    f.this_offset = offset;
                    f.slot = slot;
                    f.returns = declared.returns; // an override may return a derived pointer
                    found = true;
                }
            }
            return found;
        });
        if (!found)
        {
            bases(cls, [&](IDiaSymbol *base, std::int64_t at) {
                found = found || find_slot(base, offset + at, f);
            });
        }
        return found;
    }

    bool is_public(std::uint64_t address)
    {
        return !public_name(address).empty();
    }

    std::string public_name(std::uint64_t address)
    {
        const module_info *module = module_of(address);
        if (module == nullptr)
        {
            return {};
        }
        opened_pdb &pdb = open(module->base);
        symbol s;
        DWORD rva = 0;
        const DWORD wanted = static_cast<DWORD>(address - module->base);
        if (!pdb.session || pdb.session->findSymbolByRVA(wanted, SymTagPublicSymbol, s.put()) != S_OK || !s ||
            s->get_relativeVirtualAddress(&rva) != S_OK || rva != wanted)
        {
            return {};
        }
        BSTR text = nullptr;
        if (s->get_undecoratedNameEx(0x1000 /* name only */, &text) == S_OK && text != nullptr)
        {
            const std::string out = narrow(text);
            ::SysFreeString(text);
            return out;
        }
        return name_of(s.get());
    }

    // Live Coding's patches of a module, newest first: X.patch_1.exe, X.patch_0.exe.
    std::vector<std::uint64_t> patches_of(std::uint64_t base)
    {
        std::vector<std::pair<int, std::uint64_t>> found;
        if (const module_info *module = module_of(base))
        {
            const std::string image = lower(file_name(module->image_path));
            const std::string prefix = image.substr(0, image.rfind('.')) + ".patch_";
            for (const module_info &m : modules)
            {
                const std::string candidate = lower(file_name(m.image_path));
                if (candidate.rfind(prefix, 0) == 0)
                {
                    found.emplace_back(std::atoi(candidate.c_str() + prefix.size()), m.base);
                }
            }
        }
        std::sort(found.rbegin(), found.rend());
        std::vector<std::uint64_t> out;
        for (const auto &[number, at] : found)
        {
            (void)number;
            out.push_back(at);
        }
        return out;
    }

    // Finds code for a function that has none in its own module: its original
    // module if it was declared by a patch, then the modules it imports.
    void find_copy(pdb_function &f, const std::vector<std::uint64_t> &first)
    {
        std::vector<std::uint64_t> order = first;
        for (const std::string &import : open(f.module).imports)
        {
            for (const module_info &m : modules)
            {
                if (lower(file_name(m.image_path)) == import)
                {
                    order.push_back(m.base);
                }
            }
        }
        const std::string full = (f.class_name.empty() ? "" : f.class_name + "::") + f.name;
        for (const std::uint64_t module : order)
        {
            opened_pdb &pdb = open(module);
            if (!pdb.global || module == f.module)
            {
                continue;
            }
            each(pdb.global.get(), SymTagFunction, full, [&](IDiaSymbol *s) {
                const pdb_function candidate = describe_function(s, module);
                if (candidate.address != 0 && candidate.class_name == f.class_name &&
                    candidate.is_static == f.is_static && signature(candidate) == signature(f) &&
                    candidate.returns.text() == f.returns.text() && is_public(candidate.address) &&
                    (f.class_name.empty() || has_same_size(module, f.module, f.class_name)))
                {
                    f.address = candidate.address;
                }
                return f.address != 0;
            });
            if (f.address != 0)
            {
                return;
            }
        }
    }
};

pdb_symbols::pdb_symbols(memory_reader read, module_lister modules) : state_(std::make_unique<state>())
{
    state_->read = std::move(read);
    state_->list_modules = std::move(modules);
}

pdb_symbols::~pdb_symbols() = default;

void pdb_symbols::modules_changed()
{
    state_->stale.store(true);
}

std::string pdb_symbols::unavailable()
{
    state_->load_dia();
    return state_->dia_error;
}

std::uint64_t pdb_symbols::module_at(std::uint64_t address)
{
    state_->refresh();
    const module_info *module = state_->module_of(address);
    return module != nullptr ? module->base : 0;
}

std::string pdb_symbols::public_name_at(std::uint64_t address)
{
    state_->refresh();
    return state_->public_name(address);
}

std::optional<bool> pdb_symbols::is_vtable(std::uint64_t address)
{
    const std::uint64_t module = module_at(address);
    if (module == 0)
    {
        return false;
    }
    if (!state_->open(module).global)
    {
        return std::nullopt;
    }
    return state_->public_name(address).find("vftable'") != std::string::npos;
}

pdb_scope pdb_symbols::scope_at(std::uint64_t address)
{
    pdb_scope out;
    out.module = module_at(address); // drops stale scopes
    if (const auto known = state_->scopes.find(address); known != state_->scopes.end())
    {
        return known->second;
    }
    if (out.module == 0)
    {
        throw std::runtime_error("this code belongs to no module");
    }
    (void)state_->global(out.module);
    const DWORD rva = static_cast<DWORD>(address - out.module);
    IDiaSession *session = state_->open(out.module).session.get();
    symbol at;
    if (session->findSymbolByRVA(rva, SymTagBlock, at.put()) != S_OK || !at)
    {
        (void)session->findSymbolByRVA(rva, SymTagFunction, at.put());
    }
    // Code of an inlined function: the debugger's frame 0 is that function's.
    com<IDiaEnumSymbols> inlined;
    symbol within;
    ULONG fetched = 0;
    if (at && SUCCEEDED(session->findInlineFramesByRVA(at.get(), rva, inlined.put())) && inlined &&
        inlined->Next(1, within.put(), &fetched) == S_OK && fetched == 1)
    {
        at = within;
    }
    while (at)
    {
        com<IDiaEnumSymbols> here;
        if (SUCCEEDED(session->findChildrenExByRVA(at.get(), SymTagData, nullptr, nsNone, rva, here.put())) && here)
        {
            symbol s;
            ULONG count = 0;
            while (SUCCEEDED(here->Next(1, s.put(), &count)) && count == 1)
            {
                DWORD location = LocIsNull;
                (void)s->get_locationType(&location);
                if (location != LocIsNull)
                {
                    out.locals.insert(name_of(s.get()));
                }
            }
        }
        each(at.get(), SymTagData, "", [&](IDiaSymbol *s) {
            if (out.locals.count(name_of(s)) == 0)
            {
                out.gone.insert(name_of(s));
            }
            return false;
        });
        if (tag_of(at.get()) == SymTagFunction || tag_of(at.get()) == SymTagInlineSite)
        {
            out.function = name_of(at.get());
            symbol parent;
            (void)at->get_classParent(parent.put());
            out.class_name = parent ? name_of(parent.get()) : "";
            break;
        }
        symbol up;
        (void)at->get_lexicalParent(up.put());
        at = up;
    }
    state_->scopes[address] = out;
    return out;
}

bool pdb_symbols::is_type_name(std::uint64_t module, const std::string &name)
{
    state_->refresh();
    bool found = false;
    for (const enum SymTagEnum tag : {SymTagUDT, SymTagEnum, SymTagTypedef})
    {
        each(state_->global(module), tag, name, [&](IDiaSymbol *) { return found = true; });
    }
    return found;
}

bool pdb_symbols::is_visible_name(const std::string &name, const pdb_scope &scope)
{
    if (scope.locals.count(name) != 0)
    {
        return true;
    }
    if (name == "this" || scope.gone.count(name) != 0)
    {
        return false;
    }
    state_->refresh();
    std::uint64_t module = scope.module;
    std::string rest = name;
    const std::size_t bang = name.find('!');
    if (bang != std::string::npos)
    {
        const std::string wanted = lower(name.substr(0, bang));
        rest = name.substr(bang + 1);
        module = 0;
        for (const module_info &m : state_->modules)
        {
            if (lower(m.name) == wanted)
            {
                module = m.base;
            }
        }
        if (module == 0)
        {
            return false;
        }
    }
    else if (!scope.class_name.empty() && scope.locals.count("this") != 0)
    {
        try
        {
            if (field(scope.module, scope.class_name, name))
            {
                return true;
            }
        }
        catch (const std::exception &)
        {
        }
    }
    opened_pdb &pdb = state_->open(module);
    if (!pdb.global)
    {
        return true; // can't tell: leave it to the evaluator
    }
    bool found = false;
    for (const enum SymTagEnum tag : {SymTagData, SymTagUDT, SymTagEnum, SymTagTypedef, SymTagFunction})
    {
        each(pdb.global.get(), tag, rest, [&](IDiaSymbol *) { return found = true; });
        if (found)
        {
            return true;
        }
    }
    const std::string last = last_part(rest);
    if (last.size() + 2 < rest.size())
    {
        // A static member or an enumerator
        const std::string owner = rest.substr(0, rest.size() - last.size() - 2);
        for (const enum SymTagEnum tag : {SymTagUDT, SymTagEnum})
        {
            each(pdb.global.get(), tag, owner, [&](IDiaSymbol *type) {
                each(type, SymTagData, last, [&](IDiaSymbol *) { return found = true; });
                return found;
            });
        }
    }
    return found;
}

std::uint64_t pdb_symbols::defining_module(std::uint64_t module, const std::string &name)
{
    state_->refresh();
    if (state_->record(module, name))
    {
        return module;
    }
    const std::vector<std::string> imports = state_->open(module).imports;
    for (const std::string &import : imports)
    {
        for (const module_info &m : state_->modules)
        {
            if (lower(file_name(m.image_path)) == import && state_->open(m.base).global && state_->record(m.base, name))
            {
                return m.base;
            }
        }
    }
    return 0;
}

std::uint32_t pdb_symbols::record_size(std::uint64_t module, const std::string &name)
{
    state_->refresh();
    const symbol cls = state_->record(module, name);
    ULONGLONG length = 0;
    if (cls)
    {
        (void)cls->get_length(&length);
    }
    return static_cast<std::uint32_t>(length);
}

std::vector<pdb_function> pdb_symbols::member_functions(std::uint64_t module, const std::string &record,
                                                        const std::string &name)
{
    state_->refresh();
    const std::string key = fmt::format("{:x}|{}|{}", module, record, name);
    if (const auto known = state_->functions.find(key); known != state_->functions.end())
    {
        return known->second;
    }
    std::vector<pdb_function> out;
    const std::vector<std::uint64_t> patches = state_->patches_of(module);
    std::vector<std::uint64_t> declaring = patches; // the newest declaration wins
    declaring.push_back(module);
    for (const std::uint64_t at : declaring)
    {
        if (!state_->open(at).global && at != module)
        {
            continue;
        }
        const symbol cls = state_->record(at, record);
        if (!cls)
        {
            continue;
        }
        std::vector<std::uint64_t> elsewhere{module};
        elsewhere.insert(elsewhere.end(), patches.begin(), patches.end());
        for (const auto &[s, offset] : state_->declarations(cls.get(), name, 0))
        {
            pdb_function f = state_->describe_function(s.get(), at);
            f.this_offset = offset;
            if (f.is_virtual)
            {
                if (!state_->find_slot(cls.get(), 0, f))
                {
                    throw std::runtime_error("can't find the virtual table slot of " + name);
                }
            }
            else if (f.address == 0 || at != module)
            {
                // The original function comes first even for a patched one: Live
                // Coding makes it jump to the newest version.
                const std::uint64_t patched = std::exchange(f.address, 0);
                state_->find_copy(f, elsewhere);
                f.address = f.address != 0 ? f.address : patched;
            }
            out.push_back(std::move(f));
        }
        break;
    }
    state_->functions[key] = out;
    return out;
}

std::vector<pdb_function> pdb_symbols::free_functions(std::uint64_t module, const std::string &name)
{
    state_->refresh();
    const std::string key = fmt::format("{:x}||{}", module, name);
    if (const auto known = state_->functions.find(key); known != state_->functions.end())
    {
        return known->second;
    }
    (void)state_->global(module);
    std::vector<std::uint64_t> order{module};
    for (const std::uint64_t patch : state_->patches_of(module))
    {
        order.push_back(patch);
    }
    for (const std::string &import : state_->open(module).imports)
    {
        for (const module_info &m : state_->modules)
        {
            if (lower(file_name(m.image_path)) == import)
            {
                order.push_back(m.base);
            }
        }
    }
    std::vector<pdb_function> out;
    for (const std::uint64_t at : order)
    {
        opened_pdb &pdb = state_->open(at);
        if (!pdb.global)
        {
            continue;
        }
        each(pdb.global.get(), SymTagFunction, name, [&](IDiaSymbol *s) {
            pdb_function f = state_->describe_function(s, at);
            // Another module's function only counts if that module could share it.
            if (f.class_name.empty() && f.address != 0 && (at == module || state_->is_public(f.address)))
            {
                f.name = name;
                out.push_back(std::move(f));
            }
            return false;
        });
        if (!out.empty())
        {
            break;
        }
    }
    state_->functions[key] = out;
    return out;
}

std::optional<pdb_field> pdb_symbols::field(std::uint64_t module, const std::string &record, const std::string &name)
{
    state_->refresh();
    std::optional<pdb_field> out;
    const std::function<void(IDiaSymbol *, std::int64_t)> visit = [&](IDiaSymbol *cls, std::int64_t offset) {
        bool here = false;
        each(cls, SymTagData, name, [&](IDiaSymbol *s) {
            here = true;
            DWORD location = LocIsNull;
            (void)s->get_locationType(&location);
            LONG at = 0;
            if ((location == LocIsThisRel || location == LocIsBitField) && s->get_offset(&at) == S_OK)
            {
                symbol type;
                (void)s->get_type(type.put());
                out = pdb_field{offset + at, state_->describe(type.get(), module), location == LocIsBitField};
            }
            return true;
        });
        if (!here)
        {
            state_->bases(cls, [&](IDiaSymbol *base, std::int64_t at) {
                if (!out)
                {
                    visit(base, offset + at);
                }
            });
        }
    };
    if (const symbol cls = state_->record(module, record))
    {
        visit(cls.get(), 0);
    }
    return out;
}

std::uint64_t pdb_symbols::global_variable(std::uint64_t module, const std::string &name, std::uint64_t &home)
{
    state_->refresh();
    const auto look = [&](std::uint64_t at) {
        std::uint64_t address = 0;
        if (state_->open(at).global)
        {
            each(state_->global(at), SymTagData, name, [&](IDiaSymbol *s) {
                DWORD location = LocIsNull;
                DWORD rva = 0;
                (void)s->get_locationType(&location);
                if (location == LocIsStatic && s->get_relativeVirtualAddress(&rva) == S_OK && rva != 0)
                {
                    address = at + rva;
                    home = at;
                }
                return address != 0;
            });
        }
        return address;
    };
    if (const std::uint64_t here = look(module); here != 0)
    {
        return here;
    }
    const std::vector<std::string> imports = state_->open(module).imports;
    for (const std::string &import : imports)
    {
        for (const module_info &m : state_->modules)
        {
            if (lower(file_name(m.image_path)) == import)
            {
                if (const std::uint64_t there = look(m.base); there != 0)
                {
                    return there;
                }
            }
        }
    }
    return 0;
}

std::optional<std::int64_t> pdb_symbols::base_offset(std::uint64_t module, const std::string &record,
                                                     const std::string &base)
{
    state_->refresh();
    if (record == base)
    {
        return 0;
    }
    std::optional<std::int64_t> out;
    int count = 0;
    const std::function<void(IDiaSymbol *, std::int64_t)> visit = [&](IDiaSymbol *cls, std::int64_t offset) {
        state_->bases(cls, [&](IDiaSymbol *b, std::int64_t at) {
            if (name_of(b) == base)
            {
                out = offset + at;
                ++count;
            }
            else
            {
                visit(b, offset + at);
            }
        });
    };
    if (const symbol cls = state_->record(module, record))
    {
        visit(cls.get(), 0);
    }
    return count == 1 ? out : std::nullopt;
}

bool pdb_symbols::has_vtable(std::uint64_t module, const std::string &record)
{
    state_->refresh();
    bool found = false;
    const std::function<void(IDiaSymbol *)> visit = [&](IDiaSymbol *cls) {
        each(cls, SymTagVTable, "", [&](IDiaSymbol *) { return found = true; });
        if (!found)
        {
            state_->bases(cls, [&](IDiaSymbol *base, std::int64_t at) {
                if (!found && at == 0)
                {
                    visit(base);
                }
            });
        }
    };
    if (const symbol cls = state_->record(module, record))
    {
        visit(cls.get());
    }
    return found;
}

std::optional<pdb_type> pdb_symbols::enumeration(std::uint64_t module, const std::string &name)
{
    state_->refresh();
    std::optional<pdb_type> out;
    each(state_->global(module), SymTagEnum, name, [&](IDiaSymbol *s) {
        out = state_->describe(s, module);
        return true;
    });
    return out;
}

namespace
{
std::optional<std::int64_t> constant_of(IDiaSymbol *s)
{
    VARIANT value;
    ::VariantInit(&value);
    VARIANT wide;
    ::VariantInit(&wide);
    std::optional<std::int64_t> out;
    if (s->get_value(&value) == S_OK)
    {
        if (value.vt == VT_UI8)
        {
            out = static_cast<std::int64_t>(value.ullVal);
        }
        else if (SUCCEEDED(::VariantChangeType(&wide, &value, 0, VT_I8)))
        {
            out = wide.llVal;
        }
    }
    ::VariantClear(&value);
    ::VariantClear(&wide);
    return out;
}
} // namespace

std::optional<std::int64_t> pdb_symbols::enumerator(std::uint64_t module, const std::string &enumeration,
                                                    const std::string &name)
{
    state_->refresh();
    std::optional<std::int64_t> out;
    each(state_->global(module), SymTagEnum, enumeration, [&](IDiaSymbol *type) {
        each(type, SymTagData, name, [&](IDiaSymbol *s) {
            out = constant_of(s);
            return true;
        });
        return out.has_value();
    });
    return out;
}

std::string pdb_symbols::enumerator_name(std::uint64_t module, const std::string &enumeration, std::int64_t value)
{
    state_->refresh();
    std::string out;
    each(state_->global(module), SymTagEnum, enumeration, [&](IDiaSymbol *type) {
        ULONGLONG size = 0;
        (void)type->get_length(&size);
        const std::uint64_t mask = size >= 8 ? ~0ull : (1ull << (size * 8)) - 1;
        each(type, SymTagData, "", [&](IDiaSymbol *s) {
            const auto constant = constant_of(s);
            if (constant &&
                (static_cast<std::uint64_t>(*constant) & mask) == (static_cast<std::uint64_t>(value) & mask))
            {
                out = name_of(s);
            }
            return !out.empty();
        });
        return true;
    });
    return out;
}
} // namespace dap_dbgeng::debugger
