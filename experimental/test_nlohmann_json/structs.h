#ifndef HEADER_C4D9A5716CA94A9A957BD71944F99696 // -*- mode:c++ -*-
#define HEADER_C4D9A5716CA94A9A957BD71944F99696

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#include <shared/enums.h>
#include <typeinfo>
#include <utility>

class EnumTraitsBase;

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct Struct;

// explicitly specialized as required.
template <class T>
inline const Struct *GetStructForType() {
    return nullptr;
}

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct StructField {
    const Struct *parent = nullptr;
    const char *name = nullptr;
    const char *type_name = nullptr;
    size_t offset = 0;

    // Size should really be part of the type info, but... C++, innit.
    //
    // TODO (perhaps): could use std::type_index to have a std::map (or
    // whatever) to fixed properties such as this.
    size_t size = 0;
    const std::type_info &type;

    // Non-null if the field's type has an associated Struct.
    const Struct *struct_type = nullptr;

    // Non-null if the field's type has an associated EnumTraits.
    const EnumTraitsBase *enum_type = nullptr;

    const StructField *next = nullptr;

    StructField(const char *name,
                const std::type_info &type,
                const char *type_name,
                size_t offset,
                size_t size,
                const Struct *struct_type,
                const EnumTraitsBase *enum_type);

    void *GetPtr(void *object) const;
    const void *GetPtr(const void *object) const;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
struct TypedStructField : public StructField {
    TypedStructField(const char *name,
                     const char *type_name,
                     size_t offset)
        : StructField(name, typeid(T), type_name, offset, sizeof(T), GetStructForType<T>(), GetEnumTraitsForType<T>()) {
    }
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

struct Struct {
    template <class T>
    Struct(const char *name_, const T *)
        : name(name_)
        , size(sizeof(T))
        , alignment(alignof(T)) {
    }

    virtual ~Struct() = default;

    const char *name = nullptr;
    const StructField *first_field = nullptr;
    size_t size = 0;
    size_t alignment = 0;
    bool is_initialised = false;

    virtual void Copy(void *dest, const void *src) const = 0;
    virtual void Move(void *dest, void *src) const = 0;
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

template <class T>
struct TypedStruct : public Struct {
    using Struct::Struct;

    void Copy(void *dest_, const void *src_) const override {
        auto *dest = (T *)dest_;
        const auto *src = (const T *)src_;

        *dest = *src;
    }

    void Move(void *dest_, void *src_) const override {
        auto *dest = (T *)dest_;
        auto *src = (T *)src_;

        *dest = std::move(*src);
    }
};

//////////////////////////////////////////////////////////////////////////
//////////////////////////////////////////////////////////////////////////

#endif
