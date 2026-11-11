#include "JsArgConverter.h"
#include "jsr_common.h"
#include "ObjectManager.h"
#include "JniSignatureParser.h"
#include "JsArgToArrayConverter.h"
#include "ArgConverter.h"
#include "NumericCasts.h"
#include "NativeScriptException.h"
#include <cstdlib>

using namespace std;
using namespace tns;

namespace {
    std::string TakePendingException(napi_env env) {
        bool pending = false;
        napi_is_exception_pending(env, &pending);
        if (!pending) {
            return std::string();
        }
        napi_value exception;
        napi_get_and_clear_last_exception(env, &exception);
        napi_value text;
        if (napi_coerce_to_string(env, exception, &text) != napi_ok) {
            napi_get_and_clear_last_exception(env, &exception);
            return std::string("unknown error");
        }
        return ArgConverter::ConvertToString(env, text);
    }

    bool CoerceToNumber(napi_env env, napi_value value, napi_value *number) {
        napi_valuetype type;
        if (napi_typeof(env, value, &type) != napi_ok) {
            return false;
        }
        if (type == napi_number) {
            *number = value;
            return true;
        }
        return napi_coerce_to_number(env, value, number) == napi_ok;
    }

    const char *TypeName(napi_valuetype type) {
        switch (type) {
            case napi_undefined:
                return "undefined";
            case napi_null:
                return "null";
            case napi_boolean:
                return "boolean";
            case napi_number:
                return "number";
            case napi_string:
                return "string";
            case napi_symbol:
                return "symbol";
            case napi_function:
                return "function";
            case napi_bigint:
                return "bigint";
            default:
                return "object";
        }
    }
}

JsArgConverter::JsArgConverter(napi_env env, napi_value caller, napi_value *args, size_t argc,
                               const std::string &methodSignature, MetadataEntry *entry, JNIEnv *jniEnv,
                               ObjectManager *objectManager)
        : m_env(env), m_jniEnv(jniEnv), m_objectManager(objectManager), m_isValid(true),
          m_error(Error()) {
    int napiProvidedArgumentsLength = argc;
    m_argsLen = 1 + napiProvidedArgumentsLength;

    if (m_argsLen > 0) {
        if ((entry != nullptr) && (entry->getIsResolved())) {
            if (entry->parsedSig.empty()) {
                JniSignatureParser parser(methodSignature);
                entry->parsedSig = parser.Parse();
            }
            m_tokens = &entry->parsedSig;
        } else {
            JniSignatureParser parser(methodSignature);
            m_ownedTokens = parser.Parse();
            m_tokens = &m_ownedTokens;
        }

        m_isValid = ConvertArg(env, caller, 0);

        if (!m_isValid) {
            throw NativeScriptException("Error while converting argument!");
        }

        for (size_t i = 0; i < napiProvidedArgumentsLength; i++) {
            m_isValid = ConvertArg(env, args[i], i + 1);

            if (!m_isValid) {
                break;
            }
        }
    }
}

JsArgConverter::JsArgConverter(napi_env env, napi_value *args, size_t argc,
                               bool hasImplementationObject, const std::string &methodSignature,
                               MetadataEntry *entry, JNIEnv *jniEnv, ObjectManager *objectManager)
        : m_env(env), m_jniEnv(jniEnv), m_objectManager(objectManager), m_isValid(true),
          m_error(Error()) {
    m_argsLen = !hasImplementationObject ? argc : argc - 1;

    if (m_argsLen > 0) {
        if ((entry != nullptr) && (entry->getIsResolved())) {
            if (entry->parsedSig.empty()) {
                JniSignatureParser parser(methodSignature);
                entry->parsedSig = parser.Parse();
            }
            m_tokens = &entry->parsedSig;
        } else {
            JniSignatureParser parser(methodSignature);
            m_ownedTokens = parser.Parse();
            m_tokens = &m_ownedTokens;
        }

        for (size_t i = 0; i < m_argsLen; i++) {
            m_isValid = ConvertArg(env, args[i], i);

            if (!m_isValid) {
                break;
            }
        }
    }
}

JsArgConverter::JsArgConverter(napi_env env, napi_value *args, size_t argc,
                               const std::string &methodSignature)
        : m_env(env), m_isValid(true), m_error(Error()) {
    m_argsLen = argc;

    JniSignatureParser parser(methodSignature);
    m_ownedTokens = parser.Parse();
    m_tokens = &m_ownedTokens;

    for (size_t i = 0; i < m_argsLen; i++) {
        m_isValid = ConvertArg(env, args[i], i);

        if (!m_isValid) {
            break;
        }
    }
}

tns::BufferCastType JsArgConverter::GetCastType(napi_typedarray_type type) {
    switch (type) {
        case napi_uint16_array:
        case napi_int16_array:
            return tns::BufferCastType::Short;
        case napi_uint32_array:
        case napi_int32_array:
            return tns::BufferCastType::Int;
        case napi_float32_array:
            return tns::BufferCastType::Float;
        case napi_float64_array:
            return tns::BufferCastType::Double;
        case napi_bigint64_array:
        case napi_biguint64_array:
            return tns::BufferCastType::Long;
        default:
            return tns::BufferCastType::Byte;
    }
}

bool JsArgConverter::ConvertArg(napi_env env, napi_value arg, int index) {
    napi_status status;
    bool success = false;

    char buff[1024];
    buff[0] = '\0';

    const auto &typeSignature = (*m_tokens)[index];

    // Record only the failing index up front (cheap). The default diagnostic
    // string is built lazily in GetError() from m_tokens[index], so the common
    // success path pays no per-argument string allocation. A NAPI_GUARD early
    // `return false` below still leaves m_error.index set for GetError().
    m_error.index = index;

    if (arg == nullptr) {
        SetConvertedObject(index, nullptr);
        success = false;
    } else {
        napi_valuetype argType;
        NAPI_GUARD(napi_typeof(m_env, arg, &argType)) {
            return false;
        }

        if (argType == napi_object || argType == napi_function) {
            bool isArray;
            NAPI_GUARD(napi_is_array(m_env, arg, &isArray)) {
                return false;
            }

            if (isArray) {
                success = typeSignature[0] == '[';

                std::string failure;
                if (success) {
                    uint32_t length;
                    NAPI_GUARD(napi_get_array_length(env, arg, &length)) {
                        return false;
                    }
                    success = ConvertJavaScriptArray(env, arg, length, index, failure);
                }

                if (!success) {
                    snprintf(buff, sizeof(buff), "Cannot convert array to %s at index %d%s%s",
                             typeSignature.c_str(), index, failure.empty() ? "" : ": ",
                             failure.c_str());
                }
            } else {

                CastType castType = CastType::None;

#ifdef USE_HOST_OBJECT
                // A non-ok status here just means "not a host object" (some
                // engines, e.g. PrimJS, return an error rather than data=NULL for
                // plain objects); treat it as no host data and continue.
                void *data = nullptr;
                napi_get_host_object_data(env, arg, &data);
                if (data) {
                    castType = CastType::None;
                } else {
                    castType = NumericCasts::GetCastType(env, arg);
                }
#else
                castType = NumericCasts::GetCastType(m_env, arg);
#endif

                CastType castTypeCheck = NumericCasts::GetCastType(env, arg);
                if (castTypeCheck != CastType::None) {
                    castType = castTypeCheck;
                }
                napi_value castValue;
                napi_valuetype valueType = napi_undefined;
                if (castType != CastType::None) {
                    castValue = NumericCasts::GetCastValue(m_env, arg);
                    if (castValue != nullptr) {
                        NAPI_GUARD(napi_typeof(env, castValue, &valueType)) {
                            return false;
                        }
                    }
                }

                JniLocalRef obj;

                auto objectManager = m_objectManager != nullptr
                                     ? m_objectManager
                                     : Runtime::GetRuntime(m_env)->GetObjectManager();

                JEnv jEnv = GetJEnv();

                switch (castType) {
                    case CastType::Char:
                        if (valueType == napi_string) {
                            string value = ArgConverter::ConvertToString(m_env, castValue);
                            m_args[index].c = (jchar) value[0];
                            success = true;
                        }
                        break;

                    case CastType::Byte:
                        if (valueType == napi_string) {
                            string strValue = ArgConverter::ConvertToString(m_env, castValue);
                            int byteArg = atoi(strValue.c_str());
                            jbyte value = (jbyte) byteArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        } else if (valueType == napi_number) {
                            int byteArg = napi_util::get_int32(env, castValue);
                            jbyte value = (jbyte) byteArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        }

                        break;

                    case CastType::Short:
                        if (valueType == napi_string) {
                            string strValue = ArgConverter::ConvertToString(m_env, castValue);
                            int shortArg = atoi(strValue.c_str());
                            jshort value = (jshort) shortArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        } else if (valueType == napi_number) {
                            int shortArg;
                            NAPI_GUARD(napi_get_value_int32(m_env, castValue, &shortArg)) {
                                return false;
                            }
                            jshort value = (jshort) shortArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        }
                        break;

                    case CastType::Long:
                        if (valueType == napi_string) {
                            string strValue = ArgConverter::ConvertToString(m_env, castValue);
                            int64_t longArg = atoll(strValue.c_str());
                            jlong value = (jlong) longArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        } else if (valueType == napi_number) {
                            int64_t longArg;
                            NAPI_GUARD(napi_get_value_int64(m_env, castValue, &longArg)) {
                                return false;
                            }
                            jlong value = (jlong) longArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        }
                        break;

                    case CastType::Float:
                        if (valueType == napi_number) {
                            double floatArg;
                            NAPI_GUARD(napi_get_value_double(m_env, castValue, &floatArg)) {
                                return false;
                            }
                            jfloat value = (jfloat) floatArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        }
                        break;

                    case CastType::Double:
                        if (valueType == napi_number) {
                            double doubleArg;
                            NAPI_GUARD(napi_get_value_double(m_env, castValue, &doubleArg)) {
                                return false;
                            }
                            jdouble value = (jdouble) doubleArg;
                            success = ConvertFromCastFunctionObject(value, index);
                        }
                        break;

                    case CastType::None:
                        obj = objectManager->GetJavaObjectByJsObject(arg);

                        if (obj.IsNull()) {
                            bool isArrayBuffer = false;
                            bool isDataView = false;
                            bool isTypedArray = false;

                            NAPI_GUARD(napi_is_arraybuffer(env, arg, &isArrayBuffer)) {
                                return false;
                            }
                            if (!isArrayBuffer) {
                                NAPI_GUARD(napi_is_typedarray(env, arg, &isTypedArray)) {
                                    return false;
                                }
                                if (!isTypedArray) {
                                    NAPI_GUARD(napi_is_dataview(env, arg, &isDataView)) {
                                        return false;
                                    }
                                }
                            }

                            if (isArrayBuffer || isDataView || isTypedArray) {
                                obj = JsArgConverter::GetByteBuffer(env, arg, isArrayBuffer,
                                                                    isTypedArray, isDataView);
                            }
                        }

#ifdef USE_HOST_OBJECT
                        if (!data) {
#endif
                            napi_value nullNode;
                            NAPI_GUARD(napi_get_named_property(env, arg, PROP_KEY_NULL_NODE_NAME, &nullNode)) {
                                return false;
                            }
                            if (!napi_util::is_null_or_undefined(env, nullNode)) {
                                SetConvertedObject(index, nullptr);
                                success = true;
                                break;
                            }
#ifdef USE_HOST_OBJECT
                        }
#endif

                        success = !obj.IsNull();

                        if (success) {
                            SetConvertedObject(index, obj.Move(), false);
                        } else {
                            if (napi_util::is_number_object(env, arg)) {
                                success = ConvertJavaScriptNumber(env, arg, index, true);
                                break;
                            } else if (napi_util::is_string_object(env, arg)) {
                                napi_value stringValue = napi_util::valueOf(env, arg);
                                success = ConvertJavaScriptString(env, stringValue, index);
                                break;
                            } else if (napi_util::is_boolean_object(env, arg)) {
                                napi_value boolValue = napi_util::valueOf(env, arg);
                                success = ConvertJavaScriptBoolean(env, boolValue, index);
                                break;
                            }

                            if (!success) {
                                sprintf(buff, "Cannot convert object to %s at index %d",
                                        typeSignature.c_str(), index);
                            }
                        }
                        break;

                    default:
                        throw NativeScriptException("Unsupported cast type");
                }
            }
        } else if (argType == napi_number) {
            success = ConvertJavaScriptNumber(env, arg, index, false);

            if (!success) {
                sprintf(buff, "Cannot convert number to %s at index %d", typeSignature.c_str(),
                        index);
            }
        } else if (argType == napi_boolean) {
            success = ConvertJavaScriptBoolean(env, arg, index);

            if (!success) {
                sprintf(buff, "Cannot convert boolean to %s at index %d", typeSignature.c_str(),
                        index);
            }
        } else if (argType == napi_string) {
            success = ConvertJavaScriptString(env, arg, index);

            if (!success) {
                sprintf(buff, "Cannot convert string to %s at index %d", typeSignature.c_str(),
                        index);
            }
        } else if (argType == napi_undefined || argType == napi_null) {
            SetConvertedObject(index, nullptr);
            success = true;
        } else {
            SetConvertedObject(index, nullptr);
            success = false;
            snprintf(buff, sizeof(buff), "Cannot convert %s to %s at index %d", TypeName(argType),
                     typeSignature.c_str(), index);
        }
    }

    if (!success) {
        m_error.index = index;
        // Keep the seeded default when no specific message was formatted (buff
        // untouched), avoiding a garbage/empty message.
        if (buff[0] != '\0') {
            m_error.msg = string(buff);
        }
    }

    return success;
}


void JsArgConverter::SetConvertedObject(int index, jobject obj, bool isGlobal) {
    m_args[index].l = obj;
    if ((obj != nullptr) && !isGlobal) {
        m_args_refs[m_args_refs_size++] = index;
    }
}

bool JsArgConverter::ConvertJavaScriptNumber(napi_env env, napi_value jsValue, int index,
                                             bool isNumberObject = false) {
    napi_status status;
    bool success = true;

    jvalue value = {0};

    const auto &typeSignature = (*m_tokens)[index];

    const char typePrefix = typeSignature[0];

    switch (typePrefix) {
        case 'B': { // byte
            int32_t intValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_int32(env, napi_util::valueOf(env, jsValue), &intValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_int32(env, jsValue, &intValue)) {
                    return false;
                }
            }
            value.b = (jbyte) intValue;
            break;
        }
        case 'S': { // short
            int intValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_int32(env, napi_util::valueOf(env, jsValue), &intValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_int32(env, jsValue, &intValue)) {
                    return false;
                }
            }
            value.s = (jshort) intValue;
            break;
        }
        case 'I': { // int
            int intValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_int32(env, napi_util::valueOf(env, jsValue), &intValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_int32(env, jsValue, &intValue)) {
                    return false;
                }
            }
            value.i = (jint) intValue;
            break;
        }
        case 'J': { // long
            int64_t intValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_int64(env, napi_util::valueOf(env, jsValue), &intValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_int64(env, jsValue, &intValue)) {
                    return false;
                }
            }
            value.j = (jlong) intValue;
            break;
        }
        case 'F': { // float
            double doubleValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_double(env, napi_util::valueOf(env, jsValue), &doubleValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_double(env, jsValue, &doubleValue)) {
                    return false;
                }
            }
            value.f = (jfloat) doubleValue;
            break;
        }
        case 'D': { // double
            double doubleValue;
            if (isNumberObject) {
                NAPI_GUARD(napi_get_value_double(env, napi_util::valueOf(env, jsValue), &doubleValue)) {
                    return false;
                }
            } else {
                NAPI_GUARD(napi_get_value_double(env, jsValue, &doubleValue)) {
                    return false;
                }
            }
            value.d = (jdouble) doubleValue;
            break;
        }
        default:
            success = false;
            break;
    }

    if (success) {
        m_args[index] = value;
    }

    return success;
}

bool JsArgConverter::ConvertJavaScriptBoolean(napi_env env, napi_value jsValue, int index) {
    napi_status status;
    bool success;

    const auto &typeSignature = (*m_tokens)[index];

    if (typeSignature == "Z") {
        bool argValue;
        NAPI_GUARD(napi_get_value_bool(env, jsValue, &argValue)) {
            return false;
        }

        jboolean value = argValue ? JNI_TRUE : JNI_FALSE;
        m_args[index].z = value;
        success = true;
    } else {
        success = false;
    }

    return success;
}

bool JsArgConverter::ConvertJavaScriptString(napi_env env, napi_value jsValue, int index) {
    jstring stringObject = ArgConverter::ConvertToJavaString(env, jsValue);
    SetConvertedObject(index, stringObject);
    return true;
}

bool JsArgConverter::ConvertJavaScriptArray(napi_env env, napi_value source, size_t length,
                                            int index, std::string &failure) {
    if (length > INT32_MAX) {
        return false;
    }
    const jsize arrLength = static_cast<jsize>(length);

    const auto &arraySignature = (*m_tokens)[index];

    auto fail = [&]() {
        failure = TakePendingException(env);
        return false;
    };
    auto numberAt = [&](jsize i, napi_value &number) {
        napi_value element;
        return napi_get_element(env, source, i, &element) == napi_ok &&
               CoerceToNumber(env, element, &number);
    };
    auto int32At = [&](jsize i, int32_t &value) {
        napi_value number;
        return numberAt(i, number) && napi_get_value_int32(env, number, &value) == napi_ok;
    };
    auto doubleAt = [&](jsize i, double &value) {
        napi_value number;
        return numberAt(i, number) && napi_get_value_double(env, number, &value) == napi_ok;
    };

    jarray arr = nullptr;

    JEnv jenv = GetJEnv();
    switch (arraySignature[1]) {
        case 'Z': {
            std::vector<jboolean> bools(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                napi_value element;
                napi_value truthy;
                bool boolValue;
                if (napi_get_element(env, source, i, &element) != napi_ok ||
                    napi_coerce_to_bool(env, element, &truthy) != napi_ok ||
                    napi_get_value_bool(env, truthy, &boolValue) != napi_ok) {
                    return fail();
                }
                bools[i] = (jboolean) boolValue;
            }
            arr = jenv.NewBooleanArray(arrLength);
            jenv.SetBooleanArrayRegion((jbooleanArray) arr, 0, arrLength, bools.data());
            break;
        }
        case 'B': {
            std::vector<jbyte> bytes(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                int32_t intValue;
                if (!int32At(i, intValue)) {
                    return fail();
                }
                bytes[i] = (jbyte) intValue;
            }
            arr = jenv.NewByteArray(arrLength);
            jenv.SetByteArrayRegion((jbyteArray) arr, 0, arrLength, bytes.data());
            break;
        }
        case 'C': {
            std::vector<jchar> chars(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                napi_value element;
                napi_value text;
                size_t str_len;
                if (napi_get_element(env, source, i, &element) != napi_ok ||
                    napi_coerce_to_string(env, element, &text) != napi_ok ||
                    napi_get_value_string_utf8(env, text, nullptr, 0, &str_len) != napi_ok) {
                    return fail();
                }
                std::string str(str_len, '\0');
                if (napi_get_value_string_utf8(env, text, &str[0], str_len + 1, &str_len) !=
                    napi_ok) {
                    return fail();
                }
                chars[i] = (jchar) str[0];
            }
            arr = jenv.NewCharArray(arrLength);
            jenv.SetCharArrayRegion((jcharArray) arr, 0, arrLength, chars.data());
            break;
        }
        case 'S': {
            std::vector<jshort> shorts(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                int32_t intValue;
                if (!int32At(i, intValue)) {
                    return fail();
                }
                shorts[i] = (jshort) intValue;
            }
            arr = jenv.NewShortArray(arrLength);
            jenv.SetShortArrayRegion((jshortArray) arr, 0, arrLength, shorts.data());
            break;
        }
        case 'I': {
            std::vector<jint> ints(arrLength);
            std::vector<double> numbers(arrLength);
            uint32_t copied = 0;
            bool bulk = js_get_array_doubles(env, source, numbers.data(), arrLength, &copied) == napi_ok &&
                        copied == arrLength;
            for (jsize i = 0; bulk && i < arrLength; i++) {
                bulk = numbers[i] >= INT32_MIN && numbers[i] <= INT32_MAX;
                ints[i] = (jint) numbers[i];
            }
            for (jsize i = 0; !bulk && i < arrLength; i++) {
                int32_t intValue;
                if (!int32At(i, intValue)) {
                    return fail();
                }
                ints[i] = (jint) intValue;
            }
            arr = jenv.NewIntArray(arrLength);
            jenv.SetIntArrayRegion((jintArray) arr, 0, arrLength, ints.data());
            break;
        }
        case 'J': {
            std::vector<jlong> longs(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                napi_value number;
                int64_t intValue;
                if (!numberAt(i, number) ||
                    napi_get_value_int64(env, number, &intValue) != napi_ok) {
                    return fail();
                }
                longs[i] = (jlong) intValue;
            }
            arr = jenv.NewLongArray(arrLength);
            jenv.SetLongArrayRegion((jlongArray) arr, 0, arrLength, longs.data());
            break;
        }
        case 'F': {
            std::vector<jfloat> floats(arrLength);
            for (jsize i = 0; i < arrLength; i++) {
                double doubleValue;
                if (!doubleAt(i, doubleValue)) {
                    return fail();
                }
                floats[i] = (jfloat) doubleValue;
            }
            arr = jenv.NewFloatArray(arrLength);
            jenv.SetFloatArrayRegion((jfloatArray) arr, 0, arrLength, floats.data());
            break;
        }
        case 'D': {
            std::vector<jdouble> doubles(arrLength);
            uint32_t copied = 0;
            bool bulk = js_get_array_doubles(env, source, doubles.data(), arrLength, &copied) == napi_ok &&
                        copied == arrLength;
            for (jsize i = 0; !bulk && i < arrLength; i++) {
                if (!doubleAt(i, doubles[i])) {
                    return fail();
                }
            }
            arr = jenv.NewDoubleArray(arrLength);
            jenv.SetDoubleArrayRegion((jdoubleArray) arr, 0, arrLength, doubles.data());
            break;
        }
        case 'L': {
            jclass elementClass = jenv.FindClass(arraySignature.substr(2, arraySignature.length() - 3));
            JniLocalRef objects(jenv.NewObjectArray(arrLength, elementClass, nullptr));
            for (jsize i = 0; i < arrLength; i++) {
                napi_value element;
                if (napi_get_element(env, source, i, &element) != napi_ok) {
                    return fail();
                }
                JsArgToArrayConverter c(env, element, false, (int) Type::Null,
                                        m_objectManager != nullptr
                                        ? m_objectManager
                                        : Runtime::GetRuntime(env)->GetObjectManager());
                jenv.SetObjectArrayElement((jobjectArray) objects, i, c.GetConvertedArg());
            }
            arr = (jarray) objects.Move();
            break;
        }
        default:
            return false;
    }

    SetConvertedObject(index, arr);
    return true;
}


template<typename T>
bool JsArgConverter::ConvertFromCastFunctionObject(T value, int index) {
    bool success = false;

    const auto &typeSignature = (*m_tokens)[index];

    const char typeSignaturePrefix = typeSignature[0];

    switch (typeSignaturePrefix) {
        case 'B':
            m_args[index].b = (jbyte) value;
            success = true;
            break;

        case 'S':
            m_args[index].s = (jshort) value;
            success = true;
            break;

        case 'I':
            m_args[index].i = (jint) value;
            success = true;
            break;

        case 'J':
            m_args[index].j = (jlong) value;
            success = true;
            break;

        case 'F':
            m_args[index].f = (jfloat) value;
            success = true;
            break;

        case 'D':
            m_args[index].d = (jdouble) value;
            success = true;
            break;

        default:
            success = false;
            break;
    }

    return success;
}

int JsArgConverter::Length() const {
    return m_argsLen;
}

bool JsArgConverter::IsValid() const {
    return m_isValid;
}

jvalue *JsArgConverter::ToArgs() {
    return m_args;
}

JsArgConverter::Error JsArgConverter::GetError() const {
    Error e = m_error;
    // Build the default diagnostic lazily (only when an error is actually
    // queried and no specific message was already formatted on the failure path).
    if (e.index >= 0 && e.msg.empty() && m_tokens != nullptr &&
        e.index < (int) m_tokens->size()) {
        e.msg = "Cannot convert argument at index " + std::to_string(e.index) +
                " to " + (*m_tokens)[e.index];
    }
    return e;
}

JsArgConverter::~JsArgConverter() {
    if (m_argsLen > 0) {
        JEnv env = GetJEnv();
        for (int i = 0; i < m_args_refs_size; i++) {
            int index = m_args_refs[i];
            if (index != -1) {
                env.DeleteLocalRef(m_args[index].l);
            }
        }
    }
}

JniLocalRef JsArgConverter::GetByteBuffer(napi_env env, napi_value object, bool isArrayBuffer,
                                          bool isTypedArray, bool isDataView) {
    napi_status status;
    JEnv jEnv;

    BufferCastType bufferCastType = tns::BufferCastType::Byte;
    size_t offset = 0;
    size_t length = 0;
    void *data = nullptr;

    if (isTypedArray) {
        napi_typedarray_type type;
        napi_value arrayBuffer = nullptr;
        size_t byteOffset = 0;
        // Bail on failure: continuing would feed uninitialized arrayBuffer/offset
        // (and a possibly-null data pointer) into NewDirectByteBuffer below.
        NAPI_GUARD(napi_get_typedarray_info(env, object, &type, nullptr, &data,
                                 &arrayBuffer, &byteOffset)) {
            return JniLocalRef();
        }
        NAPI_GUARD(napi_get_arraybuffer_info(env, arrayBuffer, nullptr, &length)) {
            return JniLocalRef();
        }

        offset = byteOffset;
        bufferCastType = JsArgConverter::GetCastType(type);
    } else if (isArrayBuffer) {
        NAPI_GUARD(napi_get_arraybuffer_info(env, object, &data, &length)) {
            return JniLocalRef();
        }
    } else if (isDataView) {
        NAPI_GUARD(napi_get_dataview_info(env, object, &length, &data, nullptr,
                               &offset)) {
            return JniLocalRef();
        }
    }

    JniLocalRef directBuffer(jEnv.NewDirectByteBuffer(
        static_cast<uint8_t *>(data) + (isDataView || isTypedArray ? offset : 0), length));
    JniLocalRef directBufferClazz(jEnv.GetObjectClass(directBuffer));

    auto byteOrderId = BYTE_ORDER_METHOD_ID;

    if (!BYTE_ORDER_METHOD_ID) {
        byteOrderId = jEnv.GetMethodID(directBufferClazz, "order",
                                       "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;");
        BYTE_ORDER_METHOD_ID = byteOrderId;
    }

    JniLocalRef byteOrderClazz(jEnv.FindClass("java/nio/ByteOrder"));

    auto byteOrderEnumId = BYTE_ORDER_ENUM_ID;

    if (!byteOrderEnumId) {
        byteOrderEnumId = jEnv.GetStaticMethodID(byteOrderClazz,
                                                 "nativeOrder",
                                                 "()Ljava/nio/ByteOrder;");
        BYTE_ORDER_ENUM_ID = byteOrderEnumId;
    }

    JniLocalRef nativeByteOrder(jEnv.CallStaticObjectMethodA(byteOrderClazz,
                                                             byteOrderEnumId,
                                                             nullptr));
    directBuffer = JniLocalRef(jEnv.CallObjectMethod(directBuffer, byteOrderId,
                                                     static_cast<jobject>(nativeByteOrder)));

    JniLocalRef buffer;

    if (bufferCastType == BufferCastType::Short) {
        auto id = AS_SHORT_BUFFER;
        if (!id) {
            id = jEnv.GetMethodID(directBufferClazz, "asShortBuffer",
                                  "()Ljava/nio/ShortBuffer;");
            AS_SHORT_BUFFER = id;
        }

        buffer = JniLocalRef(jEnv.CallObjectMethodA(directBuffer, id, nullptr));
    } else if (bufferCastType == BufferCastType::Int) {
        auto id = AS_INT_BUFFER;

        if (!id) {
            id = jEnv.GetMethodID(directBufferClazz, "asIntBuffer",
                                  "()Ljava/nio/IntBuffer;");
            AS_INT_BUFFER = id;
        }
        buffer = JniLocalRef(jEnv.CallObjectMethodA(directBuffer, id, nullptr));
    } else if (bufferCastType == BufferCastType::Long) {
        auto id = AS_LONG_BUFFER;

        if (!id) {
            id = jEnv.GetMethodID(directBufferClazz, "asLongBuffer",
                                  "()Ljava/nio/LongBuffer;");
            AS_LONG_BUFFER = id;
        }

        buffer = JniLocalRef(jEnv.CallObjectMethodA(directBuffer, id, nullptr));
    } else if (bufferCastType == BufferCastType::Float) {

        auto id = AS_FLOAT_BUFFER;
        if (!id) {
            id = jEnv.GetMethodID(directBufferClazz, "asFloatBuffer",
                                  "()Ljava/nio/FloatBuffer;");
            AS_FLOAT_BUFFER = id;
        }

        buffer = JniLocalRef(jEnv.CallObjectMethodA(directBuffer, id, nullptr));
    } else if (bufferCastType == BufferCastType::Double) {

        auto id = AS_DOUBLE_BUFFER;
        if (!id) {
            id = jEnv.GetMethodID(directBufferClazz, "asDoubleBuffer",
                                  "()Ljava/nio/DoubleBuffer;");
            AS_DOUBLE_BUFFER = id;
        }
        buffer = JniLocalRef(jEnv.CallObjectMethodA(directBuffer, id, nullptr));
    } else {
        buffer = std::move(directBuffer);
    }

    ObjectManager *objectManager = Runtime::GetRuntime(env)->GetObjectManager();

    int id = objectManager->GetOrCreateObjectId(buffer);
    JniLocalRef clazz(jEnv.GetObjectClass(buffer));
    ObjectManager::MarkObject(env, object);

    objectManager->Link(object, id, clazz);

    return objectManager->GetJavaObjectByJsObject(object);
}

jmethodID JsArgConverter::BYTE_ORDER_METHOD_ID = nullptr;
jmethodID JsArgConverter::BYTE_ORDER_ENUM_ID = nullptr;
jmethodID JsArgConverter::AS_SHORT_BUFFER = nullptr;
jmethodID JsArgConverter::AS_LONG_BUFFER = nullptr;
jmethodID JsArgConverter::AS_FLOAT_BUFFER = nullptr;
jmethodID JsArgConverter::AS_INT_BUFFER = nullptr;
jmethodID JsArgConverter::AS_DOUBLE_BUFFER = nullptr;
