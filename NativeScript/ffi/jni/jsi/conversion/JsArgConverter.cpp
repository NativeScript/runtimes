#include "JsArgConverter.h"
#include "ObjectManager.h"
#include "JniSignatureParser.h"
#include "JsArgToArrayConverter.h"
#include "ArgConverter.h"
#include "NumericCasts.h"
#include "MetadataNode.h"
#include "NativeScriptException.h"
#include <cmath>
#include <cstdlib>

using namespace std;
using namespace tns;

namespace {
    int32_t ToInt32(double value) {
        if (value >= INT32_MIN && value <= INT32_MAX) {
            return static_cast<int32_t>(value);
        }
        if (!std::isfinite(value)) {
            return 0;
        }
        double wrapped = std::fmod(std::trunc(value), 4294967296.0);
        if (wrapped < 0) {
            wrapped += 4294967296.0;
        }
        return static_cast<int32_t>(static_cast<uint32_t>(wrapped));
    }

    struct NioBuffers {
        jmethodID order;
        jobject nativeOrder;
        jmethodID asView[6];
        jclass viewClass[6];
    };

    const NioBuffers &GetNioBuffers() {
        static const NioBuffers nio = [] {
            JEnv env;
            NioBuffers n{};
            jclass byteBuffer = env.FindClass("java/nio/ByteBuffer");
            jclass byteOrder = env.FindClass("java/nio/ByteOrder");

            n.order = env.GetMethodID(byteBuffer, "order", "(Ljava/nio/ByteOrder;)Ljava/nio/ByteBuffer;");
            auto nativeOrderId = env.GetStaticMethodID(byteOrder, "nativeOrder", "()Ljava/nio/ByteOrder;");
            JniLocalRef nativeOrder(env.CallStaticObjectMethodA(byteOrder, nativeOrderId, nullptr));
            n.nativeOrder = env.NewGlobalRef(nativeOrder);

            struct View {
                BufferCastType type;
                const char *method;
                const char *className;
            };
            const View views[] = {
                    {BufferCastType::Byte,   nullptr,          "java/nio/ByteBuffer"},
                    {BufferCastType::Short,  "asShortBuffer",  "java/nio/ShortBuffer"},
                    {BufferCastType::Int,    "asIntBuffer",    "java/nio/IntBuffer"},
                    {BufferCastType::Long,   "asLongBuffer",   "java/nio/LongBuffer"},
                    {BufferCastType::Float,  "asFloatBuffer",  "java/nio/FloatBuffer"},
                    {BufferCastType::Double, "asDoubleBuffer", "java/nio/DoubleBuffer"},
            };
            for (const auto &view : views) {
                auto i = static_cast<int>(view.type);
                n.viewClass[i] = env.FindClass(view.className);
                if (view.method != nullptr) {
                    n.asView[i] = env.GetMethodID(byteBuffer, view.method,
                                                  string("()L") + view.className + ";");
                }
            }
            return n;
        }();
        return nio;
    }

    // The napi tree reads the element type from napi_get_typedarray_info. There is
    // no engine:: equivalent -- typed arrays are not part of the engine contract --
    // so the element type is taken from the view's own constructor name, which is
    // the same information by another route and needs no per-engine support.
    std::string ConstructorName(JsRuntime &rt, const JsValue &object) {
        auto ctor = object.asObjectBorrowed(rt).getProperty(rt, "constructor");
        if (!ctor.isObject()) return "object";
        auto name = ctor.asObjectBorrowed(rt).getProperty(rt, "name");
        if (!name.isString()) return "object";
        return name.asString(rt).utf8(rt);
    }

    tns::BufferCastType GetBufferCastType(JsRuntime &rt, const JsValue &view) {
        std::string n = ConstructorName(rt, view);

        if (n == "Int16Array" || n == "Uint16Array") return tns::BufferCastType::Short;
        if (n == "Int32Array" || n == "Uint32Array") return tns::BufferCastType::Int;
        if (n == "Float32Array") return tns::BufferCastType::Float;
        if (n == "Float64Array") return tns::BufferCastType::Double;
        if (n == "BigInt64Array" || n == "BigUint64Array") return tns::BufferCastType::Long;
        return tns::BufferCastType::Byte;
    }

    bool ReleaseCollectedBuffer(JsRuntime &rt, const JsValue &object, ObjectManager *objectManager,
                                int id) {
        return id != -1 && JsArgConverter::IsArrayBufferLike(rt, object) && objectManager->ReleaseIfCollected(id);
    }

    size_t SameLayoutElementSize(const std::string &typeName, char javaElementType) {
        switch (javaElementType) {
            case 'B':
                return typeName == "Int8Array" || typeName == "Uint8Array" ||
                       typeName == "Uint8ClampedArray" ? 1 : 0;
            case 'S':
            case 'C':
                return typeName == "Int16Array" || typeName == "Uint16Array" ? 2 : 0;
            case 'I':
                return typeName == "Int32Array" || typeName == "Uint32Array" ? 4 : 0;
            case 'J':
                return typeName == "BigInt64Array" || typeName == "BigUint64Array" ? 8 : 0;
            case 'F':
                return typeName == "Float32Array" ? 4 : 0;
            case 'D':
                return typeName == "Float64Array" ? 8 : 0;
            default:
                return 0;
        }
    }

    bool ReadBuffer(JsRuntime &rt, const JsValue &object, uint8_t **data, size_t *length,
                    BufferCastType *castType) {
        auto borrowed = object.asObjectBorrowed(rt);
        if (borrowed.isArrayBuffer(rt)) {
            auto arrayBuffer = borrowed.getArrayBuffer(rt);
            *data = arrayBuffer.data(rt);
            *length = arrayBuffer.size(rt);
            return true;
        }

        const bool isTypedArray = js_util::is_typedarray(rt, object);
        if (!isTypedArray && !js_util::is_dataview(rt, object)) {
            return false;
        }
        auto bufferValue = borrowed.getProperty(rt, "buffer");
        if (!bufferValue.isObject()) {
            return false;
        }
        auto arrayBuffer = bufferValue.asObject(rt).getArrayBuffer(rt);
        *data = arrayBuffer.data(rt) +
                (size_t) js_util::get_number(borrowed.getPropertyBorrowed(rt, "byteOffset"));
        *length = (size_t) js_util::get_number(borrowed.getPropertyBorrowed(rt, "byteLength"));
        if (isTypedArray) {
            *castType = GetBufferCastType(rt, object);
        }
        return true;
    }
}

JsArgConverter::JsArgConverter(JsRuntime &rt, const JsValue &caller, const JsValue *args, size_t argc,
                               const std::string &methodSignature, MetadataEntry *entry, JNIEnv *jniEnv,
                               ObjectManager *objectManager)
        : m_rt(&rt), m_jniEnv(jniEnv), m_objectManager(objectManager), m_isValid(true),
          m_error(Error()) {
    int providedArgumentsLength = argc;
    m_argsLen = 1 + providedArgumentsLength;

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

        m_isValid = ConvertArg(rt, caller, 0);

        if (!m_isValid) {
            throw NativeScriptException("Error while converting argument!");
        }

        for (size_t i = 0; i < providedArgumentsLength; i++) {
            m_isValid = ConvertArg(rt, args[i], i + 1);

            if (!m_isValid) {
                break;
            }
        }
    }
}

JsArgConverter::JsArgConverter(JsRuntime &rt, const JsValue *args, size_t argc,
                               bool hasImplementationObject, const std::string &methodSignature,
                               MetadataEntry *entry, JNIEnv *jniEnv, ObjectManager *objectManager)
        : m_rt(&rt), m_jniEnv(jniEnv), m_objectManager(objectManager), m_isValid(true),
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
            m_isValid = ConvertArg(rt, args[i], i);

            if (!m_isValid) {
                break;
            }
        }
    }
}

JsArgConverter::JsArgConverter(JsRuntime &rt, const JsValue *args, size_t argc,
                               const std::string &methodSignature)
        : m_rt(&rt), m_isValid(true), m_error(Error()) {
    m_argsLen = argc;

    JniSignatureParser parser(methodSignature);
    m_ownedTokens = parser.Parse();
    m_tokens = &m_ownedTokens;

    for (size_t i = 0; i < m_argsLen; i++) {
        m_isValid = ConvertArg(rt, args[i], i);

        if (!m_isValid) {
            break;
        }
    }
}

bool JsArgConverter::ConvertArg(JsRuntime &rt, const JsValue &arg, int index) {
    bool success = false;

    char buff[1024];
    buff[0] = '\0';

    const auto &typeSignature = (*m_tokens)[index];

    // Record only the failing index up front (cheap). The default diagnostic
    // string is built lazily in GetError() from m_tokens[index], so the common
    // success path pays no per-argument string allocation.
    m_error.index = index;

    if (arg.isObject()) {
        if (js_util::is_array(rt, arg)) {
            success = typeSignature[0] == '[';

            std::string failure;
            if (success) {
                success = ConvertJavaScriptArray(rt, arg, arg.asObjectBorrowed(rt).getArray(rt).size(rt),
                                                 index, failure);
            }

            if (!success) {
                snprintf(buff, sizeof(buff), "Cannot convert array to %s at index %d%s%s",
                         typeSignature.c_str(), index, failure.empty() ? "" : ": ",
                         failure.c_str());
            }
        } else {
            auto objectManager = m_objectManager != nullptr
                                 ? m_objectManager
                                 : Runtime::GetRuntime(rt)->GetObjectManager();

            bool isHostObject = objectManager->IsHostObject(arg);

            CastType castType = isHostObject ? CastType::None
                                             : NumericCasts::GetCastType(rt, arg);

            JsValue castValue;
            if (castType != CastType::None) {
                castValue = NumericCasts::GetCastValue(rt, arg);
            }

            JniLocalRef obj;

            JEnv jEnv = GetJEnv();

            switch (castType) {
                case CastType::Char:
                    if (castValue.isString()) {
                        string value = ArgConverter::ConvertToString(rt, castValue);
                        m_args[index].c = (jchar) value[0];
                        success = true;
                    }
                    break;

                case CastType::Byte:
                    if (castValue.isString()) {
                        string strValue = ArgConverter::ConvertToString(rt, castValue);
                        int byteArg = atoi(strValue.c_str());
                        jbyte value = (jbyte) byteArg;
                        success = ConvertFromCastFunctionObject(value, index);
                    } else if (castValue.isNumber()) {
                        jbyte value = (jbyte) js_util::get_int32(castValue);
                        success = ConvertFromCastFunctionObject(value, index);
                    }

                    break;

                case CastType::Short:
                    if (castValue.isString()) {
                        string strValue = ArgConverter::ConvertToString(rt, castValue);
                        int shortArg = atoi(strValue.c_str());
                        jshort value = (jshort) shortArg;
                        success = ConvertFromCastFunctionObject(value, index);
                    } else if (castValue.isNumber()) {
                        jshort value = (jshort) js_util::get_int32(castValue);
                        success = ConvertFromCastFunctionObject(value, index);
                    }
                    break;

                case CastType::Long:
                    if (castValue.isString()) {
                        string strValue = ArgConverter::ConvertToString(rt, castValue);
                        jlong value = (jlong) atoll(strValue.c_str());
                        success = ConvertFromCastFunctionObject(value, index);
                    } else if (castValue.isNumber()) {
                        jlong value = (jlong) js_util::get_number(castValue);
                        success = ConvertFromCastFunctionObject(value, index);
                    }
                    break;

                case CastType::Float:
                    if (castValue.isNumber()) {
                        jfloat value = (jfloat) js_util::get_number(castValue);
                        success = ConvertFromCastFunctionObject(value, index);
                    }
                    break;

                case CastType::Double:
                    if (castValue.isNumber()) {
                        jdouble value = (jdouble) js_util::get_number(castValue);
                        success = ConvertFromCastFunctionObject(value, index);
                    }
                    break;

                case CastType::None: {
                    if (typeSignature[0] == '[' && IsArrayBufferLike(rt, arg)) {
                        std::string failure;
                        success = ConvertArrayBufferToJavaArray(rt, arg, index, failure);
                        if (!success) {
                            snprintf(buff, sizeof(buff), "Cannot convert %s to %s at index %d%s%s",
                                     ConstructorName(rt, arg).c_str(), typeSignature.c_str(), index,
                                     failure.empty() ? "" : ": ", failure.c_str());
                        }
                        break;
                    }

                    obj = JsArgConverter::GetOrLinkJavaObject(rt, arg, objectManager);

                    if (!isHostObject) {
                        if (MetadataNode::GetNullNode(rt, arg) != nullptr) {
                            SetConvertedObject(index, nullptr);
                            success = true;
                            break;
                        }
                    }

                    success = !obj.IsNull();

                    if (success) {
                        SetConvertedObject(index, obj.Move(), obj.IsGlobal());
                    } else {
                        if (js_util::is_number_object(rt, arg)) {
                            success = ConvertJavaScriptNumber(rt, arg, index, true);
                            break;
                        } else if (js_util::is_string_object(rt, arg)) {
                            JsValue stringValue = js_util::valueOf(rt, arg);
                            success = ConvertJavaScriptString(rt, stringValue, index);
                            break;
                        } else if (js_util::is_boolean_object(rt, arg)) {
                            JsValue boolValue = js_util::valueOf(rt, arg);
                            success = ConvertJavaScriptBoolean(rt, boolValue, index);
                            break;
                        }

                        if (!success) {
                            snprintf(buff, sizeof(buff), "Cannot convert object to %s at index %d",
                                     typeSignature.c_str(), index);
                        }
                    }
                    break;
                }

                default:
                    throw NativeScriptException("Unsupported cast type");
            }
        }
    } else if (arg.isNumber()) {
        success = ConvertJavaScriptNumber(rt, arg, index, false);

        if (!success) {
            snprintf(buff, sizeof(buff), "Cannot convert number to %s at index %d",
                     typeSignature.c_str(), index);
        }
    } else if (arg.isBool()) {
        success = ConvertJavaScriptBoolean(rt, arg, index);

        if (!success) {
            snprintf(buff, sizeof(buff), "Cannot convert boolean to %s at index %d",
                     typeSignature.c_str(), index);
        }
    } else if (arg.isString()) {
        success = ConvertJavaScriptString(rt, arg, index);

        if (!success) {
            snprintf(buff, sizeof(buff), "Cannot convert string to %s at index %d",
                     typeSignature.c_str(), index);
        }
    } else if (arg.isUndefined() || arg.isNull()) {
        SetConvertedObject(index, nullptr);
        success = true;
    } else {
        SetConvertedObject(index, nullptr);
        success = false;
        snprintf(buff, sizeof(buff), "Cannot convert %s to %s at index %d",
                 arg.isBigInt() ? "bigint" : arg.isSymbol() ? "symbol" : "value",
                 typeSignature.c_str(), index);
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

bool JsArgConverter::ConvertJavaScriptNumber(JsRuntime &rt, const JsValue &jsValue, int index,
                                             bool isNumberObject) {
    bool success = true;

    jvalue value = {0};

    const auto &typeSignature = (*m_tokens)[index];

    const char typePrefix = typeSignature[0];

    double number = isNumberObject ? js_util::get_number(js_util::valueOf(rt, jsValue))
                                   : js_util::get_number(jsValue);

    switch (typePrefix) {
        case 'B': // byte
            value.b = (jbyte) (int32_t) number;
            break;
        case 'S': // short
            value.s = (jshort) (int32_t) number;
            break;
        case 'I': // int
            value.i = (jint) (int32_t) number;
            break;
        case 'J': // long
            value.j = (jlong) (int64_t) number;
            break;
        case 'F': // float
            value.f = (jfloat) number;
            break;
        case 'D': // double
            value.d = (jdouble) number;
            break;
        default:
            success = false;
            break;
    }

    if (success) {
        m_args[index] = value;
    }

    return success;
}

bool JsArgConverter::ConvertJavaScriptBoolean(JsRuntime &rt, const JsValue &jsValue, int index) {
    bool success;

    const auto &typeSignature = (*m_tokens)[index];

    if (typeSignature == "Z") {
        m_args[index].z = js_util::get_bool(jsValue) ? JNI_TRUE : JNI_FALSE;
        success = true;
    } else {
        success = false;
    }

    return success;
}

bool JsArgConverter::ConvertJavaScriptString(JsRuntime &rt, const JsValue &jsValue, int index) {
    jstring stringObject = ArgConverter::ConvertToJavaString(rt, jsValue);
    SetConvertedObject(index, stringObject);
    return true;
}

bool JsArgConverter::ConvertJavaScriptArray(JsRuntime &rt, const JsValue &source, size_t length,
                                            int index, std::string &failure) {
    if (length > INT32_MAX) {
        return false;
    }
    const jsize arrLength = static_cast<jsize>(length);

    const auto &arraySignature = (*m_tokens)[index];

    JEnv jenv = GetJEnv();

    try {
        auto sourceObject = source.asObjectBorrowed(rt);
        const bool isArray = sourceObject.isArray(rt);
        JsArray jsArray = isArray ? sourceObject.getArray(rt) : JsArray(rt, 0);

        auto elementAt = [&](jsize i) {
            return isArray ? jsArray.getValueAtIndexBorrowed(rt, i)
                           : sourceObject.getPropertyBorrowed(rt, JsValue(static_cast<uint32_t>(i)));
        };
        auto int32At = [&](jsize i) {
            return ToInt32(js_util::to_number(rt, elementAt(i)));
        };

        jarray arr = nullptr;

        switch (arraySignature[1]) {
            case 'Z': {
                std::vector<jboolean> bools(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    bools[i] = (jboolean) js_util::to_boolean(rt, elementAt(i));
                }
                arr = jenv.NewBooleanArray(arrLength);
                jenv.SetBooleanArrayRegion((jbooleanArray) arr, 0, arrLength, bools.data());
                break;
            }
            case 'B': {
                std::vector<jbyte> bytes(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    bytes[i] = (jbyte) int32At(i);
                }
                arr = jenv.NewByteArray(arrLength);
                jenv.SetByteArrayRegion((jbyteArray) arr, 0, arrLength, bytes.data());
                break;
            }
            case 'C': {
                std::vector<jchar> chars(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    std::string str = js_util::to_string_strict(rt, elementAt(i));
                    chars[i] = str.empty() ? (jchar) 0 : (jchar) str[0];
                }
                arr = jenv.NewCharArray(arrLength);
                jenv.SetCharArrayRegion((jcharArray) arr, 0, arrLength, chars.data());
                break;
            }
            case 'S': {
                std::vector<jshort> shorts(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    shorts[i] = (jshort) int32At(i);
                }
                arr = jenv.NewShortArray(arrLength);
                jenv.SetShortArrayRegion((jshortArray) arr, 0, arrLength, shorts.data());
                break;
            }
            case 'I': {
                std::vector<jint> ints(arrLength);
                std::vector<double> numbers(arrLength);
                size_t copied = 0;
                bool bulk = isArray &&
                            jsArray.copyNumbers(rt, numbers.data(), (size_t) arrLength, &copied) &&
                            copied == (size_t) arrLength;
                for (jsize i = 0; bulk && i < arrLength; i++) {
                    bulk = numbers[i] >= INT32_MIN && numbers[i] <= INT32_MAX;
                    ints[i] = (jint) numbers[i];
                }
                for (jsize i = 0; !bulk && i < arrLength; i++) {
                    ints[i] = (jint) int32At(i);
                }
                arr = jenv.NewIntArray(arrLength);
                jenv.SetIntArrayRegion((jintArray) arr, 0, arrLength, ints.data());
                break;
            }
            case 'J': {
                std::vector<jlong> longs(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    longs[i] = (jlong) js_util::to_number(rt, elementAt(i));
                }
                arr = jenv.NewLongArray(arrLength);
                jenv.SetLongArrayRegion((jlongArray) arr, 0, arrLength, longs.data());
                break;
            }
            case 'F': {
                std::vector<jfloat> floats(arrLength);
                for (jsize i = 0; i < arrLength; i++) {
                    floats[i] = (jfloat) js_util::to_number(rt, elementAt(i));
                }
                arr = jenv.NewFloatArray(arrLength);
                jenv.SetFloatArrayRegion((jfloatArray) arr, 0, arrLength, floats.data());
                break;
            }
            case 'D': {
                std::vector<jdouble> doubles(arrLength);
                size_t copied = 0;
                bool bulk = isArray &&
                            jsArray.copyNumbers(rt, doubles.data(), (size_t) arrLength, &copied) &&
                            copied == (size_t) arrLength;
                for (jsize i = 0; !bulk && i < arrLength; i++) {
                    doubles[i] = (jdouble) js_util::to_number(rt, elementAt(i));
                }
                arr = jenv.NewDoubleArray(arrLength);
                jenv.SetDoubleArrayRegion((jdoubleArray) arr, 0, arrLength, doubles.data());
                break;
            }
            case 'L': {
                jclass elementClass = jenv.FindClass(arraySignature.substr(2, arraySignature.length() - 3));
                JniLocalRef objects(jenv.NewObjectArray(arrLength, elementClass, nullptr));
                for (jsize i = 0; i < arrLength; i++) {
                    JsValue element(rt, elementAt(i));
                    JsArgToArrayConverter c(rt, element, false, (int) Type::Null,
                                            m_objectManager != nullptr
                                            ? m_objectManager
                                            : Runtime::GetRuntime(rt)->GetObjectManager());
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
    } catch (const JsError &e) {
        failure = e.what();
        return false;
    }
}


bool JsArgConverter::ConvertArrayBufferToJavaArray(JsRuntime &rt, const JsValue &source, int index,
                                                   std::string &failure) {
    const char elementType = (*m_tokens)[index][1];

    uint8_t *data = nullptr;
    size_t byteLength = 0;
    size_t elementSize = 1;
    auto castType = BufferCastType::Byte;

    if (js_util::is_typedarray(rt, source)) {
        const std::string typeName = ConstructorName(rt, source);
        elementSize = SameLayoutElementSize(typeName, elementType);
        if (elementSize == 0) {
            if (typeName == "BigInt64Array" || typeName == "BigUint64Array") {
                return false;
            }
            const double count = js_util::get_number(source.asObjectBorrowed(rt).getPropertyBorrowed(rt, "length"));
            return ConvertJavaScriptArray(rt, source, (size_t) count, index, failure);
        }
        if (!ReadBuffer(rt, source, &data, &byteLength, &castType)) {
            return false;
        }
    } else if (elementType != 'B' || !ReadBuffer(rt, source, &data, &byteLength, &castType)) {
        return false;
    }

    const size_t count = byteLength / elementSize;
    if (count > INT32_MAX) {
        return false;
    }
    const auto length = static_cast<jsize>(count);
    const auto *bytes = static_cast<const uint8_t *>(data);

    JEnv jenv = GetJEnv();
    jarray arr;
    switch (elementType) {
        case 'B':
            arr = jenv.NewByteArray(length);
            if (length > 0) {
                jenv.SetByteArrayRegion((jbyteArray) arr, 0, length, reinterpret_cast<const jbyte *>(bytes));
            }
            break;
        case 'S':
            arr = jenv.NewShortArray(length);
            if (length > 0) {
                jenv.SetShortArrayRegion((jshortArray) arr, 0, length, reinterpret_cast<const jshort *>(bytes));
            }
            break;
        case 'C':
            arr = jenv.NewCharArray(length);
            if (length > 0) {
                jenv.SetCharArrayRegion((jcharArray) arr, 0, length, reinterpret_cast<const jchar *>(bytes));
            }
            break;
        case 'I':
            arr = jenv.NewIntArray(length);
            if (length > 0) {
                jenv.SetIntArrayRegion((jintArray) arr, 0, length, reinterpret_cast<const jint *>(bytes));
            }
            break;
        case 'J':
            arr = jenv.NewLongArray(length);
            if (length > 0) {
                jenv.SetLongArrayRegion((jlongArray) arr, 0, length, reinterpret_cast<const jlong *>(bytes));
            }
            break;
        case 'F':
            arr = jenv.NewFloatArray(length);
            if (length > 0) {
                jenv.SetFloatArrayRegion((jfloatArray) arr, 0, length, reinterpret_cast<const jfloat *>(bytes));
            }
            break;
        case 'D':
            arr = jenv.NewDoubleArray(length);
            if (length > 0) {
                jenv.SetDoubleArrayRegion((jdoubleArray) arr, 0, length, reinterpret_cast<const jdouble *>(bytes));
            }
            break;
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

JniLocalRef JsArgConverter::GetOrLinkJavaObject(JsRuntime &rt, const JsValue &object,
                                                ObjectManager *objectManager) {
    int id = -1;
    JniLocalRef javaObject;
    bool released = false;
    try {
        javaObject = objectManager->GetJavaObjectByJsObject(object, &id);
    } catch (NativeScriptException &) {
        released = ReleaseCollectedBuffer(rt, object, objectManager, id);
        if (!released) {
            throw;
        }
    }
    if (!javaObject.IsNull()) {
        return javaObject;
    }
    if (id != -1 && !released && !ReleaseCollectedBuffer(rt, object, objectManager, id)) {
        return javaObject;
    }

    uint8_t *data = nullptr;
    size_t length = 0;
    auto castType = BufferCastType::Byte;
    if (!ReadBuffer(rt, object, &data, &length, &castType)) {
        return javaObject;
    }

    if (length > INT32_MAX) {
        throw NativeScriptException("Cannot pass a buffer larger than 2 GiB to Java");
    }

    const auto &nio = GetNioBuffers();
    auto type = static_cast<int>(castType);

    JEnv jEnv;
    JniLocalRef bytes(jEnv.NewDirectByteBuffer(data, static_cast<jlong>(length)));
    JniLocalRef ordered(jEnv.CallObjectMethod(bytes, nio.order, nio.nativeOrder));
    JniLocalRef view;
    if (nio.asView[type] != nullptr) {
        view = JniLocalRef(jEnv.CallObjectMethodA(ordered, nio.asView[type], nullptr));
    }
    JniLocalRef &buffer = view.IsNull() ? ordered : view;

    objectManager->LinkBuffer(object, buffer, nio.viewClass[type]);

    return std::move(buffer);
}

bool JsArgConverter::IsArrayBufferLike(JsRuntime &rt, const JsValue &object) {
    return object.asObjectBorrowed(rt).isArrayBuffer(rt) || js_util::is_typedarray(rt, object) ||
           js_util::is_dataview(rt, object);
}
