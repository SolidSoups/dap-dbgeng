// Values through the debugger data model: the engine behind `dx`.
//
// IDebugSymbolGroup2 (debugger_session_inspection.cpp) predates natvis, so it
// shows an FString as "class FString". The data model applies loaded natvis
// files: FString displays its text, TArray its elements. Variables, watch,
// hover and logpoints read through here when the host exposes the data model,
// and fall back to the symbol-group path when it does not.

#include "debugger/debugger_session.h"

#include "debugger/debugger_session_internal.h"

// DbgModel.h declares its IIDs with DEFINE_GUID; define them in this one
// translation unit (selectany, so a second definition elsewhere is harmless).
#include <initguid.h>

#include <DbgModel.h>

namespace dap_dbgeng::debugger
{
namespace
{
// Children past this count are cut off; a TArray of 100k elements would
// otherwise stall the variables request.
constexpr std::size_t kMaxModelChildren = 1000;

template <class T> class com_ptr
{
  public:
    com_ptr() = default;
    ~com_ptr()
    {
        reset();
    }
    com_ptr(const com_ptr &) = delete;
    com_ptr &operator=(const com_ptr &) = delete;

    T **put()
    {
        reset();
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
    T *detach()
    {
        T *p = ptr_;
        ptr_ = nullptr;
        return p;
    }
    void reset()
    {
        if (ptr_ != nullptr)
        {
            ptr_->Release();
            ptr_ = nullptr;
        }
    }

  private:
    T *ptr_ = nullptr;
};

struct bstr_holder
{
    BSTR value = nullptr;
    ~bstr_holder()
    {
        if (value != nullptr)
        {
            ::SysFreeString(value);
        }
    }
};

std::string narrow(const wchar_t *text)
{
    if (text == nullptr || *text == L'\0')
    {
        return {};
    }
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
    if (text.empty())
    {
        return {};
    }
    const int length = ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring out(static_cast<std::size_t>(length > 0 ? length - 1 : 0), L'\0');
    if (length > 1)
    {
        ::MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), length);
    }
    return out;
}

ModelObjectKind kind_of(IModelObject *object)
{
    ModelObjectKind kind = ObjectNoValue;
    if (FAILED(object->GetKind(&kind)))
    {
        return ObjectNoValue;
    }
    return kind;
}

// The object's native type kind (UDT, pointer, enum, ...), if it has a type.
std::optional<TypeKind> type_kind_of(IModelObject *object)
{
    com_ptr<IDebugHostType> type;
    if (FAILED(object->GetTypeInfo(type.put())) || !type)
    {
        return std::nullopt;
    }
    TypeKind kind = TypeUDT;
    if (FAILED(type->GetTypeKind(&kind)))
    {
        return std::nullopt;
    }
    return kind;
}

std::string type_name_of(IModelObject *object)
{
    com_ptr<IDebugHostType> type;
    if (FAILED(object->GetTypeInfo(type.put())) || !type)
    {
        return {};
    }
    bstr_holder name;
    if (FAILED(type->GetName(&name.value)))
    {
        return {};
    }
    return narrow(name.value);
}

std::uint32_t type_size_of(IModelObject *object)
{
    com_ptr<IDebugHostType> type;
    ULONG64 size = 0;
    if (FAILED(object->GetTypeInfo(type.put())) || !type || FAILED(type->GetSize(&size)))
    {
        return 0;
    }
    return static_cast<std::uint32_t>(size);
}

std::uint64_t address_of(IModelObject *object, IDebugHost *host)
{
    const ModelObjectKind kind = kind_of(object);
    if (kind != ObjectTargetObject && kind != ObjectTargetObjectReference)
    {
        return 0;
    }
    Location location{};
    if (FAILED(object->GetLocation(&location)))
    {
        return 0;
    }
    if (location.HostDefined == 0)
    {
        return location.Offset;
    }
    // A stack local: its place is relative to the frame. Fails for one that lives in a register.
    com_ptr<IDebugHostContext> context;
    com_ptr<IDebugHostMemory2> memory;
    Location linear{};
    if (FAILED(object->GetContext(context.put())) || !context || host == nullptr ||
        FAILED(host->QueryInterface(__uuidof(IDebugHostMemory2), reinterpret_cast<void **>(memory.put()))) ||
        FAILED(memory->LinearizeLocation(context.get(), location, &linear)) || linear.HostDefined != 0)
    {
        return 0;
    }
    return linear.Offset;
}

std::optional<std::uint64_t> pointer_value_of(IModelObject *object)
{
    if (type_kind_of(object) != TypePointer)
    {
        return std::nullopt;
    }
    VARIANT value;
    ::VariantInit(&value);
    if (FAILED(object->GetIntrinsicValue(&value)))
    {
        return std::nullopt;
    }
    std::optional<std::uint64_t> result;
    if (value.vt == VT_UI8 || value.vt == VT_I8)
    {
        result = value.ullVal;
    }
    ::VariantClear(&value);
    return result;
}

std::string format_variant(const VARIANT &value)
{
    switch (value.vt)
    {
    case VT_BOOL:
        return value.boolVal != VARIANT_FALSE ? "true" : "false";
    case VT_I1:
        return std::to_string(static_cast<int>(value.cVal));
    case VT_UI1:
        return std::to_string(static_cast<unsigned>(value.bVal));
    case VT_I2:
        return std::to_string(value.iVal);
    case VT_UI2:
        return std::to_string(value.uiVal);
    case VT_I4:
    case VT_INT:
        return std::to_string(value.lVal);
    case VT_UI4:
    case VT_UINT:
        return std::to_string(value.ulVal);
    case VT_I8:
        return std::to_string(value.llVal);
    case VT_UI8:
        return std::to_string(value.ullVal);
    case VT_R4:
        return fmt::format("{}", value.fltVal);
    case VT_R8:
        return fmt::format("{}", value.dblVal);
    case VT_BSTR:
        return narrow(value.bstrVal);
    default:
        return {};
    }
}

// Natvis DisplayString, a string's text, an enum's name: whatever the data
// model would print after the name in `dx`.
std::string display_string_of(IModelObject *object)
{
    com_ptr<IUnknown> concept_unknown;
    if (SUCCEEDED(object->GetConcept(IID_IStringDisplayableConcept, concept_unknown.put(), nullptr)) && concept_unknown)
    {
        // GetConcept returns the concept interface itself; it must not be QI'd.
        auto *displayable = reinterpret_cast<IStringDisplayableConcept *>(concept_unknown.get());
        bstr_holder text;
        if (SUCCEEDED(displayable->ToDisplayString(object, nullptr, &text.value)))
        {
            std::string result = narrow(text.value);
            if (!result.empty())
            {
                return result;
            }
        }
    }
    return {};
}

std::string value_text_of(IModelObject *object)
{
    const ModelObjectKind kind = kind_of(object);
    if (kind == ObjectError)
    {
        std::string message = display_string_of(object);
        if (message.empty())
        {
            VARIANT value;
            ::VariantInit(&value);
            if (SUCCEEDED(object->GetIntrinsicValue(&value)))
            {
                message = format_variant(value);
                ::VariantClear(&value);
            }
        }
        return fmt::format("<error: {}>", message.empty() ? "unknown" : message);
    }

    std::string text = display_string_of(object);
    if (!text.empty())
    {
        return text;
    }

    if (const auto pointer = pointer_value_of(object))
    {
        return fmt::format("0x{:016x}", *pointer);
    }
    if (kind == ObjectIntrinsic)
    {
        VARIANT value;
        ::VariantInit(&value);
        if (SUCCEEDED(object->GetIntrinsicValue(&value)))
        {
            text = format_variant(value);
            ::VariantClear(&value);
        }
        return text;
    }
    if (kind == ObjectTargetObject || kind == ObjectTargetObjectReference || kind == ObjectSynthetic)
    {
        return "{...}";
    }
    return {};
}

// A type without its typedefs.
void final_type(com_ptr<IDebugHostType> &type)
{
    com_ptr<IDebugHostType2> named;
    bool is_typedef = false;
    if (type && SUCCEEDED(type->QueryInterface(IID_IDebugHostType2, reinterpret_cast<void **>(named.put()))) && named &&
        SUCCEEDED(named->IsTypedef(&is_typedef)) && is_typedef)
    {
        com_ptr<IDebugHostType2> target;
        if (SUCCEEDED(named->GetTypedefFinalBaseType(target.put())) && target)
        {
            *type.put() = target.detach();
        }
    }
}

// The name without "const ", and where the type was declared.
void name_type(IDebugHostType *type, typed_value &out)
{
    bstr_holder name;
    if (SUCCEEDED(type->GetName(&name.value)))
    {
        out.type = narrow(name.value);
    }
    for (const std::string prefix : {"const ", "volatile "})
    {
        if (out.type.rfind(prefix, 0) == 0)
        {
            out.type.erase(0, prefix.size());
        }
    }
    com_ptr<IDebugHostModule> module;
    Location base{};
    if (SUCCEEDED(type->GetContainingModule(module.put())) && module && SUCCEEDED(module->GetBaseLocation(&base)))
    {
        out.module = base.Offset;
    }
}

void read_intrinsic(IModelObject *object, typed_value &out)
{
    VARIANT value;
    ::VariantInit(&value);
    if (FAILED(object->GetIntrinsicValue(&value)))
    {
        return;
    }
    const auto integer = [&out](std::int64_t bits, std::uint32_t size, bool is_signed) {
        out.kind = typed_value::kind_t::integer;
        out.bits = static_cast<std::uint64_t>(bits);
        out.size = size;
        out.is_signed = is_signed;
    };
    const auto floating = [&out](double number, std::uint32_t size) {
        out.kind = typed_value::kind_t::floating;
        std::memcpy(&out.bits, &number, sizeof(number));
        out.size = size;
    };
    switch (value.vt)
    {
    case VT_BOOL:
        out.kind = typed_value::kind_t::boolean;
        out.bits = value.boolVal != VARIANT_FALSE ? 1 : 0;
        out.size = 1;
        break;
    case VT_I1:
        integer(static_cast<signed char>(value.cVal), 1, true);
        break;
    case VT_UI1:
        integer(value.bVal, 1, false);
        break;
    case VT_I2:
        integer(value.iVal, 2, true);
        break;
    case VT_UI2:
        integer(value.uiVal, 2, false);
        break;
    case VT_I4:
    case VT_INT:
        integer(value.lVal, 4, true);
        break;
    case VT_UI4:
    case VT_UINT:
        integer(value.ulVal, 4, false);
        break;
    case VT_I8:
        integer(value.llVal, 8, true);
        break;
    case VT_UI8:
        integer(static_cast<std::int64_t>(value.ullVal), 8, false);
        break;
    case VT_R4:
        floating(value.fltVal, 4);
        break;
    case VT_R8:
        floating(value.dblVal, 8);
        break;
    default:
        break;
    }
    ::VariantClear(&value);
}

typed_value typed_value_of(IModelObject *object, IDebugHost *host)
{
    typed_value out;
    com_ptr<IDebugHostType> type;
    if (FAILED(object->GetTypeInfo(type.put())) || !type)
    {
        read_intrinsic(object, out); // a literal, or a result without a type
        return out;
    }
    final_type(type);
    TypeKind kind = TypeUDT;
    if (FAILED(type->GetTypeKind(&kind)))
    {
        return out;
    }
    out.address = address_of(object, host);
    switch (kind)
    {
    case TypeUDT:
    {
        ULONG64 size = 0;
        (void)type->GetSize(&size);
        out.kind = typed_value::kind_t::record;
        out.size = static_cast<std::uint32_t>(size);
        name_type(type.get(), out);
        break;
    }
    case TypePointer:
    {
        PointerKind pointer = PointerStandard;
        (void)type->GetPointerKind(&pointer);
        if (pointer == PointerReference || pointer == PointerRValueReference)
        {
            com_ptr<IModelObject> target;
            if (FAILED(object->Dereference(target.put())) || !target || target.get() == object)
            {
                return out;
            }
            return typed_value_of(target.get(), host);
        }
        const auto value = pointer_value_of(object);
        com_ptr<IDebugHostType> pointee;
        if (pointer != PointerStandard || !value || FAILED(type->GetBaseType(pointee.put())) || !pointee)
        {
            return out;
        }
        final_type(pointee);
        TypeKind pointee_kind = TypeIntrinsic;
        (void)pointee->GetTypeKind(&pointee_kind);
        name_type(pointee.get(), out);
        out.kind = typed_value::kind_t::pointer;
        out.points_at_record = pointee_kind == TypeUDT;
        out.bits = *value;
        out.size = 8;
        break;
    }
    case TypeEnum:
        read_intrinsic(object, out);
        if (out.kind == typed_value::kind_t::integer)
        {
            out.kind = typed_value::kind_t::enumeration;
        }
        name_type(type.get(), out);
        break;
    case TypeIntrinsic:
        read_intrinsic(object, out);
        name_type(type.get(), out);
        break;
    default:
        break;
    }
    return out;
}

bool has_iterable(IModelObject *object)
{
    com_ptr<IUnknown> concept_unknown;
    return SUCCEEDED(object->GetConcept(IID_IIterableConcept, concept_unknown.put(), nullptr)) && concept_unknown;
}

bool may_have_children(IModelObject *object)
{
    const ModelObjectKind kind = kind_of(object);
    if (kind == ObjectTargetObject || kind == ObjectTargetObjectReference || kind == ObjectSynthetic)
    {
        return true;
    }
    if (const auto pointer = pointer_value_of(object))
    {
        return *pointer != 0;
    }
    return has_iterable(object);
}
} // namespace

// One held model object per handle: `raw` handles list native fields only
// (the "[Raw View]" child of a visualized object).
struct debugger_session::model_state
{
    struct entry
    {
        IModelObject *object = nullptr;
        bool raw = false;
    };

    IDataModelManager *manager = nullptr;
    IDebugHost *host = nullptr;
    IDebugHostEvaluator2 *evaluator = nullptr;
    std::map<std::uint64_t, entry> handles;
    std::uint64_t next_handle = 1;

    ~model_state()
    {
        release_handles();
        if (evaluator != nullptr)
        {
            evaluator->Release();
        }
        if (host != nullptr)
        {
            host->Release();
        }
        if (manager != nullptr)
        {
            manager->Release();
        }
    }

    void release_handles()
    {
        for (auto &[handle, held] : handles)
        {
            (void)handle;
            held.object->Release();
        }
        handles.clear();
    }

    std::uint64_t hold(IModelObject *object, bool raw)
    {
        object->AddRef();
        const std::uint64_t handle = next_handle++;
        handles[handle] = entry{object, raw};
        return handle;
    }

    model_value make_value(const std::string &name, IModelObject *object)
    {
        model_value value;
        value.name = name;
        value.value = value_text_of(object);
        value.type = type_name_of(object);
        value.address = address_of(object, host);
        value.size = value.address != 0 ? type_size_of(object) : 0;
        if (may_have_children(object))
        {
            value.handle = hold(object, false);
        }
        return value;
    }

    std::vector<model_value> raw_children(IModelObject *object)
    {
        std::vector<model_value> out;
        for (const SymbolKind kind : {SymbolBaseClass, SymbolField})
        {
            com_ptr<IRawEnumerator> raw;
            if (FAILED(object->EnumerateRawValues(kind, RawSearchNoBases, raw.put())) || !raw)
            {
                continue;
            }
            while (out.size() < kMaxModelChildren)
            {
                bstr_holder name;
                SymbolKind child_kind = Symbol;
                com_ptr<IModelObject> child;
                const HRESULT hr = raw->GetNext(&name.value, &child_kind, child.put());
                if (hr == E_BOUNDS || (FAILED(hr) && !child))
                {
                    break;
                }
                if (!child)
                {
                    continue;
                }
                out.push_back(make_value(narrow(name.value), child.get()));
            }
        }
        return out;
    }

    std::vector<model_value> children(IModelObject *object, bool raw_only)
    {
        // A pointer expands to whatever it points at, one level, like VS.
        if (const auto pointer = pointer_value_of(object))
        {
            com_ptr<IModelObject> target;
            if (*pointer == 0 || FAILED(object->Dereference(target.put())) || !target)
            {
                return {};
            }
            return children(target.get(), raw_only);
        }
        if (raw_only)
        {
            return raw_children(object);
        }

        std::vector<model_value> out;
        bool has_raw_view_key = false;

        // Keys: natvis <Item> entries and synthetic properties.
        com_ptr<IKeyEnumerator> keys;
        if (SUCCEEDED(object->EnumerateKeyValues(keys.put())) && keys)
        {
            while (out.size() < kMaxModelChildren)
            {
                bstr_holder key;
                com_ptr<IModelObject> child;
                const HRESULT hr = keys->GetNext(&key.value, child.put(), nullptr);
                if (hr == E_BOUNDS || (FAILED(hr) && !child))
                {
                    break; // a failed read with an error object still shows
                }
                if (!child || kind_of(child.get()) == ObjectMethod)
                {
                    continue;
                }
                std::string name = narrow(key.value);
                if (name.find("Raw View") != std::string::npos)
                {
                    has_raw_view_key = true;
                }
                out.push_back(make_value(name, child.get()));
            }
        }

        // Iterable: natvis <ArrayItems>/<IndexListItems>, TArray elements.
        com_ptr<IUnknown> concept_unknown;
        if (SUCCEEDED(object->GetConcept(IID_IIterableConcept, concept_unknown.put(), nullptr)) && concept_unknown)
        {
            auto *iterable = reinterpret_cast<IIterableConcept *>(concept_unknown.get());
            com_ptr<IModelIterator> iterator;
            if (SUCCEEDED(iterable->GetIterator(object, iterator.put())) && iterator)
            {
                for (std::size_t index = 0; out.size() < kMaxModelChildren; ++index)
                {
                    com_ptr<IModelObject> element;
                    const HRESULT hr = iterator->GetNext(element.put(), 0, nullptr, nullptr);
                    if (hr == E_BOUNDS || (FAILED(hr) && !element))
                    {
                        break;
                    }
                    if (element)
                    {
                        out.push_back(make_value(fmt::format("[{}]", index), element.get()));
                    }
                }
            }
        }

        const ModelObjectKind kind = kind_of(object);
        const bool is_target = kind == ObjectTargetObject || kind == ObjectTargetObjectReference;
        if (out.empty())
        {
            // No visualizer: the native fields and base classes.
            return raw_children(object);
        }
        if (is_target && !has_raw_view_key)
        {
            // A visualized object: keep the native layout one click away.
            model_value raw_view;
            raw_view.name = "[Raw View]";
            raw_view.type = type_name_of(object);
            raw_view.handle = hold(object, true);
            out.push_back(std::move(raw_view));
        }
        return out;
    }
};

debugger_session::model_state *debugger_session::ensure_model()
{
    if (model_)
    {
        return model_.get();
    }
    com_ptr<IHostDataModelAccess> access;
    if (FAILED(client_->QueryInterface(IID_IHostDataModelAccess, reinterpret_cast<void **>(access.put()))) || !access)
    {
        return nullptr;
    }
    auto state = std::make_shared<model_state>();
    if (FAILED(access->GetDataModel(&state->manager, &state->host)) || state->host == nullptr)
    {
        return nullptr;
    }
    if (FAILED(state->host->QueryInterface(IID_IDebugHostEvaluator2, reinterpret_cast<void **>(&state->evaluator))) ||
        state->evaluator == nullptr)
    {
        return nullptr;
    }
    model_ = std::move(state);
    return model_.get();
}

void debugger_session::invalidate_model_handles()
{
    model_handles_stale_.store(true);
}

void debugger_session::release_stale_model_handles()
{
    if (model_handles_stale_.exchange(false) && model_)
    {
        model_->release_handles();
    }
}

// Loads Unreal's natvis once modules are known: the editor's own engine folder
// has Engine/Extras/VisualStudioDebugging/Unreal.natvis. Extra files can be
// listed in DAPDBGENG_NATVIS, separated by ';'.
void debugger_session::ensure_visualizers()
{
    if (visualizers_attempted_)
    {
        return;
    }
    std::vector<module_info> modules;
    try
    {
        modules = get_modules();
    }
    catch (const std::exception &)
    {
        return;
    }
    if (modules.empty())
    {
        return; // not attached yet; try again on the next call
    }
    visualizers_attempted_ = true;

    std::vector<std::filesystem::path> files;
    for (const module_info &module : modules)
    {
        const std::string upper = to_upper_invariant(module.image_path);
        const std::size_t engine = upper.find("\\ENGINE\\BINARIES\\");
        if (engine != std::string::npos)
        {
            files.push_back(std::filesystem::path(module.image_path.substr(0, engine)) / "Engine" / "Extras" /
                            "VisualStudioDebugging" / "Unreal.natvis");
            break;
        }
    }
    char *extra = nullptr;
    std::size_t extra_length = 0;
    if (_dupenv_s(&extra, &extra_length, "DAPDBGENG_NATVIS") == 0 && extra != nullptr)
    {
        std::string list = extra;
        std::free(extra);
        std::size_t start = 0;
        while (start <= list.size())
        {
            const std::size_t end = list.find(';', start);
            const std::string item = trim_both(list.substr(start, end == std::string::npos ? std::string::npos : end - start));
            if (!item.empty())
            {
                files.emplace_back(item);
            }
            if (end == std::string::npos)
            {
                break;
            }
            start = end + 1;
        }
    }
    for (const auto &file : files)
    {
        std::error_code error;
        if (std::filesystem::exists(file, error))
        {
            execute_command_with_output(fmt::format(".nvload \"{}\"", file.string()), /*suppress_output_events=*/true);
        }
    }
}

bool debugger_session::model_available()
{
    throw_if_disposed();
    return ensure_model() != nullptr;
}

model_value debugger_session::evaluate_model(std::uint32_t frame_number, const std::string &expression)
{
    com_ptr<IModelObject> result;
    evaluate_object(frame_number, expression, result.put());
    return model_->make_value(expression, result.get());
}

typed_value debugger_session::evaluate_typed(const std::string &expression)
{
    com_ptr<IModelObject> result;
    evaluate_object(0, expression, result.put());
    return typed_value_of(result.get(), model_->host);
}

// Whether `object.name` is a method of the data model, like Count on an array.
bool debugger_session::has_model_method(const std::string &object, const std::string &name)
{
    com_ptr<IModelObject> result;
    com_ptr<IModelObject> method;
    evaluate_object(0, object, result.put());
    return SUCCEEDED(result->GetKeyValue(widen(name).c_str(), method.put(), nullptr)) && method &&
           kind_of(method.get()) == ObjectMethod;
}

// What a logpoint prints for an object of `type` at an address, natvis included.
// Empty if it can't be told.
std::string debugger_session::object_text(std::uint64_t module, const std::string &type, std::uint64_t address)
{
    model_state *model = ensure_model();
    com_ptr<IDebugHostSymbols> symbols;
    com_ptr<IDebugHostContext> context;
    com_ptr<IDebugHostModule> owner;
    com_ptr<IDebugHostType> found;
    com_ptr<IModelObject> object;
    Location at{};
    at.Offset = module;
    if (model == nullptr ||
        FAILED(model->host->QueryInterface(IID_IDebugHostSymbols, reinterpret_cast<void **>(symbols.put()))) ||
        FAILED(model->host->GetCurrentContext(context.put())) ||
        FAILED(symbols->FindModuleByLocation(context.get(), at, owner.put())) || !owner ||
        FAILED(owner->FindTypeByName(widen(type).c_str(), found.put())) || !found)
    {
        return {};
    }
    at.Offset = address;
    if (FAILED(model->manager->CreateTypedObject(context.get(), at, found.get(), object.put())) || !object)
    {
        return {};
    }
    return value_text_of(object.get());
}

void debugger_session::evaluate_object(std::uint32_t frame_number, const std::string &expression, IModelObject **out)
{
    throw_if_disposed();
    model_state *model = ensure_model();
    if (model == nullptr)
    {
        throw std::runtime_error("The debugger data model is not available.");
    }
    release_stale_model_handles();
    ensure_visualizers();

    // The data model evaluates in the engine's current scope frame.
    execute_command_with_output(fmt::format(".frame {}", frame_number), /*suppress_output_events=*/true);
    com_ptr<IDebugHostContext> context;
    check_hr(model->host->GetCurrentContext(context.put()), "Could not get the current debug host context");

    // "Module!symbol": the evaluator rejects the prefix (dx strips it itself).
    // Load that one module's symbols, then evaluate without the prefix; the
    // name then resolves in the loaded module. One module is cheap; an
    // unqualified name with nothing loaded searches every module instead.
    std::string text = expression;
    const std::size_t bang = text.find('!');
    if (bang != std::string::npos && bang > 0)
    {
        std::size_t start = bang;
        while (start > 0 &&
               (std::isalnum(static_cast<unsigned char>(text[start - 1])) != 0 || text[start - 1] == '_'))
        {
            --start;
        }
        if (start < bang)
        {
            execute_command_with_output(fmt::format("ld {}", text.substr(start, bang - start)),
                                        /*suppress_output_events=*/true);
            text.erase(start, bang - start + 1);
        }
    }

    const std::wstring wide = widen(text);
    com_ptr<IModelObject> result;
    const HRESULT hr =
        model->evaluator->EvaluateExpression(context.get(), wide.c_str(), nullptr, result.put(), nullptr);
    if (FAILED(hr) || !result || kind_of(result.get()) == ObjectError)
    {
        const std::string message = result ? value_text_of(result.get()) : std::string{};
        throw std::runtime_error(message.empty() ? fmt::format("Could not evaluate '{}'.", expression) : message);
    }
    *out = result.detach();
}

std::vector<model_value> debugger_session::get_model_locals(std::uint32_t frame_number)
{
    // `@$curframe` is dx shorthand for Debugger.State.DebuggerVariables.curframe;
    // the evaluator does not know it, so walk those keys from the root
    // namespace. Never evaluate local names one by one: a name the evaluator
    // cannot bind in the frame falls back to a global symbol search that
    // enumerates every loaded module (minutes on Unreal's PDBs).
    throw_if_disposed();
    model_state *model = ensure_model();
    if (model == nullptr)
    {
        throw std::runtime_error("The debugger data model is not available.");
    }
    release_stale_model_handles();
    ensure_visualizers();
    execute_command_with_output(fmt::format(".frame {}", frame_number), /*suppress_output_events=*/true);

    com_ptr<IModelObject> current;
    check_hr(model->manager->GetRootNamespace(current.put()), "Could not get the data model root namespace");
    for (const wchar_t *key : {L"Debugger", L"State", L"DebuggerVariables", L"curframe"})
    {
        com_ptr<IModelObject> next;
        if (FAILED(current->GetKeyValue(key, next.put(), nullptr)) || !next)
        {
            throw std::runtime_error(fmt::format("Data model key '{}' is missing.", narrow(key)));
        }
        current.reset();
        *current.put() = next.detach();
    }

    // Parameters first, then locals, like Visual Studio's Locals window.
    std::vector<model_value> values;
    std::set<std::string> seen;
    for (const wchar_t *group : {L"Parameters", L"LocalVariables"})
    {
        com_ptr<IModelObject> container;
        com_ptr<IKeyEnumerator> keys;
        if (FAILED(current->GetKeyValue(group, container.put(), nullptr)) || !container ||
            FAILED(container->EnumerateKeyValues(keys.put())) || !keys)
        {
            continue;
        }
        while (values.size() < kMaxModelChildren)
        {
            bstr_holder key;
            com_ptr<IModelObject> local;
            const HRESULT hr = keys->GetNext(&key.value, local.put(), nullptr);
            if (hr == E_BOUNDS || (FAILED(hr) && !local))
            {
                break; // end, or an enumerator failure with nothing to show
            }
            if (!local || kind_of(local.get()) == ObjectMethod)
            {
                continue;
            }
            std::string name = narrow(key.value);
            if (seen.insert(name).second)
            {
                values.push_back(model->make_value(name, local.get()));
            }
        }
    }
    return values;
}

std::vector<model_value> debugger_session::get_model_children(std::uint64_t handle)
{
    throw_if_disposed();
    model_state *model = ensure_model();
    if (model == nullptr)
    {
        return {};
    }
    // No release_stale_model_handles() here: the handle must survive until it
    // is read. Stale handles are dropped by the next evaluate.
    const auto it = model->handles.find(handle);
    if (it == model->handles.end() || model_handles_stale_.load())
    {
        throw std::runtime_error("The value is no longer available; the target has resumed.");
    }
    // Copy: children() adds handles and may rehash the map.
    const model_state::entry held = it->second;
    return model->children(held.object, held.raw);
}

} // namespace dap_dbgeng::debugger
