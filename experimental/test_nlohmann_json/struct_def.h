#include <shared/enums.h>

#define STRUCT_BEGIN()                                                               \
    const Struct *GetStruct(const STRUCT_NAME *ptr) {                                \
        static TypedStruct<STRUCT_NAME> s_typed_struct(STRINGIZE(STRUCT_NAME), ptr); \
                                                                                     \
        if (!s_typed_struct.is_initialised) {                                        \
            const StructField **next_ptr = &s_typed_struct.first_field;

#define STRUCT_FIELD(FIELD_NAME, ...)                            \
    {                                                            \
        typedef STRUCT_NAME StructType;                          \
        typedef __VA_ARGS__ FieldType;                           \
        static TypedStructField<FieldType>                       \
            s_field(#FIELD_NAME,                                 \
                    STRINGIZE(__VA_ARGS__),                      \
                              offsetof(StructType, FIELD_NAME)); \
                                                                 \
        *next_ptr = &s_field;                                    \
        next_ptr = &s_field.next;                                \
    }

#define STRUCT_END()                      \
    s_typed_struct.is_initialised = true; \
    }                                     \
    return &s_typed_struct;               \
    }
