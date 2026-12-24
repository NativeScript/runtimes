//
// Created by Ammar Ahmed on 20/09/2024.
//
#include <atomic>
#include <cassert>
#include <chrono>
#include <string>
#include <iostream>
#include <sstream>
#include <fstream>
#include <cstdio>
#include <unistd.h>
#include <dlfcn.h>
#include "JEnv.h"
#include "CallbackHandlers.h"
#include "Util.h"
#include "JniLocalRef.h"
#include "MetadataNode.h"
#include "Coercion.h"
#include "MethodCache.h"
#include "ArgConverter.h"
#include "JsArgConverter.h"
#include "GlobalHelpers.h"
#include "WorkerWrapper.h"
#include <regex>

#ifdef USE_MIMALLOC

#include "mimalloc.h"

#endif

using namespace std;
using namespace tns;

namespace {
bool EnsureMetadataReturnType(MetadataEntry *entry) {
    if (entry == nullptr) {
        return false;
    }

    auto &returnType = entry->getReturnType();
    if (!returnType.empty()) {
        return true;
    }

    const auto &signature = entry->getSig();
    const auto closeParen = signature.find(')');
    if (closeParen == std::string::npos || closeParen + 1 >= signature.size()) {
        return false;
    }

    const auto candidate = signature.substr(closeParen + 1);
    switch (candidate[0]) {
        case 'V':
        case 'Z':
        case 'B':
        case 'C':
        case 'S':
        case 'I':
        case 'J':
        case 'F':
        case 'D':
            if (candidate.size() != 1) {
                return false;
            }
            break;
        case 'L':
            if (candidate.size() < 3 || candidate.back() != ';') {
                return false;
            }
            break;
        case '[':
            if (candidate.size() < 2) {
                return false;
            }
            break;
        default:
            return false;
    }

    returnType = candidate;
    return true;
}
}

void CallbackHandlers::Init(napi_env env) {
    JEnv jEnv;

    JAVA_LANG_STRING = jEnv.FindClass("java/lang/String");
    assert(JAVA_LANG_STRING != nullptr);

    RUNTIME_CLASS = jEnv.FindClass("com/tns/Runtime");
    assert(RUNTIME_CLASS != nullptr);

    RESOLVE_CLASS_METHOD_ID = jEnv.GetMethodID(RUNTIME_CLASS, "resolveClass",
                                               "(Ljava/lang/String;Ljava/lang/String;[Ljava/lang/String;[Ljava/lang/String;Z)Ljava/lang/Class;");
    assert(RESOLVE_CLASS_METHOD_ID != nullptr);

    CURRENT_OBJECTID_FIELD_ID = jEnv.GetFieldID(RUNTIME_CLASS, "currentObjectId", "I");
    assert(CURRENT_OBJECTID_FIELD_ID != nullptr);

    CURRENT_OBJECTCLASS_FIELD_ID = jEnv.GetFieldID(RUNTIME_CLASS, "currentObjectClass", "Ljava/lang/Class;");
    assert(CURRENT_OBJECTCLASS_FIELD_ID != nullptr);

    REGISTER_CONSTRUCTED_INSTANCE_ID = jEnv.GetMethodID(RUNTIME_CLASS, "registerConstructedInstance",
                                                        "(Ljava/lang/Object;I)J");
    assert(REGISTER_CONSTRUCTED_INSTANCE_ID != nullptr);

    REGISTER_NON_BLOCKING_METHODS_ID = jEnv.GetMethodID(RUNTIME_CLASS, "registerNonBlockingMethods",
                                                        "(I[Ljava/lang/String;)V");
    assert(REGISTER_NON_BLOCKING_METHODS_ID != nullptr);

    GET_TYPE_METADATA = jEnv.GetStaticMethodID(RUNTIME_CLASS, "getTypeMetadata",
                                               "(Ljava/lang/String;I)[Ljava/lang/String;");
    assert(GET_TYPE_METADATA != nullptr);

    ENABLE_VERBOSE_LOGGING_METHOD_ID = jEnv.GetMethodID(RUNTIME_CLASS, "enableVerboseLogging",
                                                        "()V");
    assert(ENABLE_VERBOSE_LOGGING_METHOD_ID != nullptr);

    DISABLE_VERBOSE_LOGGING_METHOD_ID = jEnv.GetMethodID(RUNTIME_CLASS, "disableVerboseLogging",
                                                         "()V");
    assert(ENABLE_VERBOSE_LOGGING_METHOD_ID != nullptr);

    MetadataNode::Init(env);

    MethodCache::Init();
}

static MetadataNode *ResolveDeclaredReturnNode(JEnv &jEnv, MetadataEntry *entry, jobject result) {
    if (entry == nullptr) return nullptr;
    if (!entry->returnClassResolved) {
        entry->returnClassResolved = true;
        const auto &returnType = entry->getReturnType();
        if (returnType.size() > 2 && returnType[0] == 'L') {
            const std::string declaredName = returnType.substr(1, returnType.size() - 2);
            jclass declaredClass = jEnv.FindClass(declaredName);
            if (declaredClass != nullptr) {
                entry->returnClass = declaredClass;
                entry->returnNode = MetadataNode::GetOrCreate(declaredName);
            } else {
                jEnv.ExceptionClear();
            }
        }
    }
    if (entry->returnClass == nullptr) return nullptr;
    JniLocalRef runtimeClass(jEnv.GetObjectClass(result));
    return jEnv.isSameObject(runtimeClass, entry->returnClass) ? entry->returnNode : nullptr;
}

napi_value CallbackHandlers::CallJavaMethod(napi_env env, napi_value caller, const string &className,
                                 const string &methodName, MetadataEntry *entry,
                                 bool isFromInterface, bool isStatic, napi_callback_info info, size_t argc, napi_value* argv,
                                 ObjectManager *objectManager,
                                 bool metadataSignatureIsUnambiguous) {

    JEnv jEnv;
    jclass clazz;
    jmethodID mid;
    const string *sig = nullptr;
    const string *returnType = nullptr;
    auto retType = MethodReturnType::Unknown;
    const MethodCache::CacheMethodInfo *mi = nullptr;
    bool isSuper = false;
    napi_status status;

    if (metadataSignatureIsUnambiguous && entry != nullptr &&
        !EnsureMetadataReturnType(entry)) {
        entry = nullptr;
        metadataSignatureIsUnambiguous = false;
    }

    if (metadataSignatureIsUnambiguous && entry != nullptr && entry->memberId == nullptr) {
        JEnv metadataEnv;
        auto metadataClass = metadataEnv.FindClass(className);
        if (metadataClass != nullptr) {
            jmethodID metadataMethod;
            jclass resolvedMetadataClass = metadataClass;
            if (isStatic && isFromInterface) {
                auto methodAndClassPair = metadataEnv.GetInterfaceStaticMethodIDAndJClass(
                        className, methodName, entry->getSig());
                metadataMethod = methodAndClassPair.first;
                if (methodAndClassPair.second != nullptr) {
                    resolvedMetadataClass = methodAndClassPair.second;
                }
            } else {
                metadataMethod = isStatic
                                 ? metadataEnv.GetStaticMethodID(metadataClass, methodName,
                                                                  entry->getSig())
                                 : metadataEnv.GetMethodID(metadataClass, methodName,
                                                           entry->getSig());
            }
            if (metadataMethod != nullptr) {
                entry->memberId = reinterpret_cast<void *>(metadataMethod);
                entry->clazz = resolvedMetadataClass;
            } else {
                metadataEnv.ExceptionClear();
                entry = nullptr;
                metadataSignatureIsUnambiguous = false;
            }
        } else {
            metadataEnv.ExceptionClear();
            entry = nullptr;
            metadataSignatureIsUnambiguous = false;
        }
    }

    if ((entry != nullptr) && (entry->getIsResolved() || metadataSignatureIsUnambiguous)) {
        auto &entrySignature = entry->getSig();
        isStatic = entry->isStatic;


        if (entry->memberId == nullptr) {
            clazz = jEnv.FindClass(className);

            if (clazz == nullptr) {
                MetadataNode *callerNode = MetadataNode::GetNodeFromHandle(env, caller);
                const string callerClassName = callerNode->GetName();

                DEBUG_WRITE("Cannot resolve class: %s while calling method: %s callerClassName: %s",
                            className.c_str(), methodName.c_str(), callerClassName.c_str());
                clazz = jEnv.FindClass(callerClassName);
                if (clazz == nullptr) {
                    //todo: plamen5kov: throw exception here
                    DEBUG_WRITE("Cannot resolve caller's class name: %s", callerClassName.c_str());
                    return nullptr;
                }

                if (isStatic) {
                    if (isFromInterface) {
                        auto methodAndClassPair = jEnv.GetInterfaceStaticMethodIDAndJClass(
                                className,
                                methodName,
                                entrySignature);
                        entry->memberId = methodAndClassPair.first;
                        clazz = methodAndClassPair.second;
                    } else {
                        entry->memberId = jEnv.GetStaticMethodID(clazz, methodName, entrySignature);
                    }
                } else {
                    entry->memberId = jEnv.GetMethodID(clazz, methodName, entrySignature);
                }

                if (entry->memberId == nullptr) {
                    //todo: plamen5kov: throw exception here
                    DEBUG_WRITE("Cannot resolve a method %s on caller class: %s",
                                methodName.c_str(), callerClassName.c_str());
                    return nullptr;
                }
            } else {
                if (isStatic) {
                    if (isFromInterface) {
                        auto methodAndClassPair = jEnv.GetInterfaceStaticMethodIDAndJClass(
                                className,
                                methodName, entrySignature);
                        entry->memberId = methodAndClassPair.first;
                        clazz = methodAndClassPair.second;
                    } else {
                        entry->memberId = jEnv.GetStaticMethodID(clazz, methodName, entrySignature);
                    }
                } else {
                    entry->memberId = jEnv.GetMethodID(clazz, methodName, entrySignature);
                }

                if (entry->memberId == nullptr) {
                    //todo: plamen5kov: throw exception here
                    DEBUG_WRITE("Cannot resolve a method %s on class: %s", methodName.c_str(),
                                className.c_str());
                    return nullptr;
                }
            }
            entry->clazz = clazz;
        }

        mid = reinterpret_cast<jmethodID>(entry->memberId);
        clazz = entry->clazz;
        sig = &entry->getSig();
        returnType = &entry->getReturnType();
        retType = entry->getRetType();
    } else {
        DEBUG_WRITE("Resolving method: %s on className %s", methodName.c_str(), className.c_str());

        clazz = jEnv.FindClass(className);
        if (clazz != nullptr) {
            mi = &MethodCache::ResolveMethodSignature(env, className, methodName, argc, argv, isStatic);
            if (mi->mid == nullptr) {
                DEBUG_WRITE("Cannot resolve class=%s, method=%s, isStatic=%d, isSuper=%d",
                            className.c_str(), methodName.c_str(), isStatic, isSuper);
                return nullptr;
            }
        } else {
            MetadataNode *callerNode = MetadataNode::GetNodeFromHandle(env, caller);
            const string callerClassName = callerNode->GetName();
            DEBUG_WRITE("Resolving method on caller class: %s.%s on className %s",
                        callerClassName.c_str(), methodName.c_str(), className.c_str());
            mi = &MethodCache::ResolveMethodSignature(env, callerClassName, methodName, argc, argv,
                                                     isStatic);
            if (mi->mid == nullptr) {
                DEBUG_WRITE(
                        "Cannot resolve class=%s, method=%s, isStatic=%d, isSuper=%d, callerClass=%s",
                        className.c_str(), methodName.c_str(), isStatic, isSuper,
                        callerClassName.c_str());
                return nullptr;
            }
        }

        clazz = mi->clazz;
        mid = mi->mid;
        sig = &mi->signature;
        returnType = &mi->returnType;
        retType = mi->retType;
    }


    if (!isStatic) {
        DEBUG_WRITE("CallJavaMethod on instance %s", methodName.c_str());
    } else {
        DEBUG_WRITE("CallJavaMethod on class %s", methodName.c_str());
    }

    // The caller (MethodCallback) passes a cached ObjectManager*; only fall back
    // to the locked env->runtime map lookup when invoked without one. Resolved
    // before the converter so object-arg conversion can reuse it too.
    if (objectManager == nullptr) {
        objectManager = Runtime::GetRuntime(env)->GetObjectManager();
    }

    JsArgConverter argConverter = (entry != nullptr && entry->isExtensionFunction)
                                  ? JsArgConverter(env, caller, argv, argc, *sig, entry, (JNIEnv *) jEnv, objectManager)
                                  : JsArgConverter(env, argv, argc, false, *sig, entry, (JNIEnv *) jEnv, objectManager);



    if (!argConverter.IsValid()) {
        JsArgConverter::Error err = argConverter.GetError();
        throw NativeScriptException(err.msg);
    }

    JniLocalRef callerJavaObject;

    jvalue *javaArgs = argConverter.ToArgs();


    if (!isStatic) {
        int objectId = -1;

        callerJavaObject = objectManager->GetJavaObjectByJsObject(caller, &objectId, &isSuper);

        if (callerJavaObject.IsNull()) {
            stringstream ss;

            napi_value new_target;
            NAPI_GUARD(napi_get_new_target(env, info, &new_target)) {}
            if (!napi_util::is_null_or_undefined(env, new_target)) {
                ss << "No java object found on which to call \"" << methodName
                   << "\" method. It is possible your Javascript object is not linked with the corresponding Java class. Try passing context(this) to the constructor function.";
            } else {
                ss << "Failed calling " << methodName << " on a " << className
                   << " instance. The JavaScript instance no longer has available Java instance counterpart.";
            }
            throw NativeScriptException(ss.str());
        }
    }


    napi_value returnValue;

    switch (retType) {
        case MethodReturnType::Void: {
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    jEnv.CallStaticVoidMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    jEnv.CallNonvirtualVoidMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    jEnv.CallVoidMethodA(callerJavaObject, mid, javaArgs);
                }
            }
            returnValue = nullptr;
            break;
        }
        case MethodReturnType::Boolean: {
            jboolean result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticBooleanMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualBooleanMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallBooleanMethodA(callerJavaObject, mid, javaArgs);
                }
            }

            NAPI_GUARD(napi_get_boolean(env, result != 0, &returnValue)) { return nullptr; }
            break;
        }
        case MethodReturnType::Byte: {
            jbyte result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticByteMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualByteMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallByteMethodA(callerJavaObject, mid, javaArgs);
                }
            }

            NAPI_GUARD(napi_create_int32(env, result, &returnValue)) { return nullptr; }
            break;
        }
        case MethodReturnType::Char: {
            jchar result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticCharMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualCharMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallCharMethodA(callerJavaObject, mid, javaArgs);
                }
            }

            returnValue = ArgConverter::convertToJsString(env, &result, 1);
            break;
        }
        case MethodReturnType::Short: {
            jshort result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticShortMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualShortMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallShortMethodA(callerJavaObject, mid, javaArgs);
                }
            }

            NAPI_GUARD(napi_create_int32(env, result, &returnValue)) { return nullptr; }

            break;
        }
        case MethodReturnType::Int: {
            jint result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticIntMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualIntMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallIntMethodA(callerJavaObject, mid, javaArgs);
                }
            }
            NAPI_GUARD(napi_create_int32(env, result, &returnValue)) { return nullptr; }
            break;

        }
        case MethodReturnType::Long: {
            jlong result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticLongMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualLongMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallLongMethodA(callerJavaObject, mid, javaArgs);
                }
            }
            returnValue = ArgConverter::ConvertFromJavaLong(env, result);
            break;
        }
        case MethodReturnType::Float: {
            jfloat result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticFloatMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualFloatMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallFloatMethodA(callerJavaObject, mid, javaArgs);
                }
            }
            NAPI_GUARD(napi_create_double(env, (double) result, &returnValue)) { return nullptr; }
            break;
        }
        case MethodReturnType::Double: {
            jdouble result;
            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticDoubleMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualDoubleMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallDoubleMethodA(callerJavaObject, mid, javaArgs);
                }
            }
            NAPI_GUARD(napi_create_double(env, (double) result, &returnValue)) { return nullptr; }
            break;
        }
        case MethodReturnType::String: {
            jobject result = nullptr;
            bool exceptionOccurred;

            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticObjectMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualObjectMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallObjectMethodA(callerJavaObject, mid, javaArgs);
                }
            }

            if (result != nullptr) {
                returnValue = ArgConverter::jstringToJsString(env, static_cast<jstring>(result));
                jEnv.DeleteLocalRef(result);
            } else {
                NAPI_GUARD(napi_get_null(env, &returnValue)) { return nullptr; }
            }

            break;
        }
        case MethodReturnType::Object: {
            jobject result = nullptr;
            bool exceptionOccurred;

            {
                NapiUnlockScope unlock(env);
                if (isStatic) {
                    result = jEnv.CallStaticObjectMethodA(clazz, mid, javaArgs);
                } else if (isSuper) {
                    result = jEnv.CallNonvirtualObjectMethodA(callerJavaObject, clazz, mid, javaArgs);
                } else {
                    result = jEnv.CallObjectMethodA(callerJavaObject, mid, javaArgs);
                }
            }


            if (result != nullptr) {
                // A declared array return can never be a java.lang.String, so skip
                // the per-return IsInstanceOf JNI probe on the array-return hot path.
                // Non-array Object/CharSequence returns can be polymorphic Strings,
                // so those still need the check.
                bool isArrayReturn = returnType != nullptr && !returnType->empty() &&
                                     (*returnType)[0] == '[';
                auto isString = !isArrayReturn && jEnv.IsInstanceOf(result, JAVA_LANG_STRING);

                if (isString) {
                    returnValue = ArgConverter::jstringToJsString(env, (jstring) result);
                } else {
                    jlong packed = objectManager->GetOrCreateObjectIdAndClass(result);
                    jint javaObjectID = ObjectManager::IdOf(packed);
                    returnValue = objectManager->GetJsObjectByJavaObject(javaObjectID);

                    if (napi_util::is_null_or_undefined(env, returnValue)) {
                        MetadataNode *returnNode = ResolveDeclaredReturnNode(jEnv, entry, result);
                        returnValue = returnNode != nullptr
                                      ? objectManager->CreateJSWrapper(javaObjectID, returnNode, entry->returnClass)
                                      : objectManager->CreateJSWrapper(javaObjectID, ObjectManager::ClassIndexOf(packed), result);
                    }
                }

                jEnv.DeleteLocalRef(result);
            } else {
                NAPI_GUARD(napi_get_null(env, &returnValue)) { return nullptr; }
            }

            break;
        }
        default: {
            returnValue = napi_util::undefined(env);
            assert(false);
            break;
        }
    }


    return returnValue;
}


class CallbackHandlers::ConstructionScope {
public:
    struct Construction {
        int id;
        jclass clazz;
    };

    ConstructionScope(jobject javaRuntime, int javaObjectId, jclass clazz)
            : _javaRuntime(javaRuntime), _previous(s_current) {
        Publish({javaObjectId, clazz});
    }

    ~ConstructionScope() {
        Publish(_previous);
    }

    ConstructionScope(const ConstructionScope &) = delete;

    ConstructionScope &operator=(const ConstructionScope &) = delete;

private:
    void Publish(const Construction &construction) {
        s_current = construction;
        JNIEnv *env = JEnv();
        if (construction.id != -1) {
            env->SetObjectField(_javaRuntime, CURRENT_OBJECTCLASS_FIELD_ID, construction.clazz);
        }
        env->SetIntField(_javaRuntime, CURRENT_OBJECTID_FIELD_ID, construction.id);
    }

    static thread_local Construction s_current;

    jobject _javaRuntime;
    Construction _previous;
};

thread_local CallbackHandlers::ConstructionScope::Construction CallbackHandlers::ConstructionScope::s_current = {-1, nullptr};

bool CallbackHandlers::RegisterInstance(napi_env env, napi_value jsObject,
                                        const std::string &fullClassName,
                                        const ArgsWrapper &argWrapper,
                                        napi_value implementationObject,
                                        bool isInterface,
                                        napi_value *jsThisProxy,
                                        const std::string &baseClassName,
                                        MetadataNode *node) {
    bool success;

    DEBUG_WRITE("RegisterInstance called for '%s'", fullClassName.c_str());

    auto runtime = Runtime::GetRuntime(env);
    auto objectManager = runtime->GetObjectManager();

    JEnv jEnv;

    jclass generatedJavaClass = ResolveClass(env, baseClassName, fullClassName,
                                             implementationObject,
                                             isInterface);

    int javaObjectID = objectManager->GenerateNewObjectID();

    objectManager->Link(jsObject, javaObjectID, nullptr, node);
    RegisterNonBlockingMethods(env, implementationObject, javaObjectID);

    // resolve constructor
    const auto &mi = MethodCache::ResolveConstructorSignature(env, argWrapper, fullClassName,
                                                       generatedJavaClass, isInterface);

    jobject instance;
    {
        ConstructionScope construction(runtime->GetJavaRuntime(), javaObjectID, generatedJavaClass);

        if (argWrapper.type == ArgType::Interface) {
            NapiUnlockScope unlock(env);
            instance = jEnv.NewObject(generatedJavaClass, mi.mid);
        } else {
            // resolve arguments before passing them on to the constructor
            //            JSToJavaConverter argConverter(isolate, argWrapper.args, mi.signature);



            JsArgConverter argConverter(env, argWrapper.argv, argWrapper.argc, mi.signature);
            auto ctorArgs = argConverter.ToArgs();

            NapiUnlockScope unlock(env);
            instance = jEnv.NewObjectA(generatedJavaClass, mi.mid, ctorArgs);
        }
    }

    // Set runtimeId field on interface and extended classes
    if (runtime->GetId() != 0 && (isInterface || implementationObject != nullptr)) {
        jfieldID runtimeIdField;
        auto itFound = jclass_to_runtimeId_cache.find(generatedJavaClass);
        if (itFound != jclass_to_runtimeId_cache.end()) {
            runtimeIdField = itFound->second;
        } else {
            runtimeIdField = jEnv.GetFieldID(generatedJavaClass, "runtimeId", "I");
            jclass_to_runtimeId_cache.emplace(generatedJavaClass, runtimeIdField);
        }
        if (runtimeIdField != nullptr) {
            jint runtimeId = runtime->GetId(); // Assuming GetId() returns the current runtime's id
            DEBUG_WRITE("Setting runtimeId %d on instance of %s", runtimeId, fullClassName.c_str());
            jEnv.SetIntField(instance, runtimeIdField, runtimeId);
        }
    }

    jlong usedMemory = jEnv.CallLongMethod(runtime->GetJavaRuntime(), REGISTER_CONSTRUCTED_INSTANCE_ID, instance, javaObjectID);

    // Reuse the runtime we already resolved instead of re-querying via env.
    runtime->AdjustAmountOfExternalAllocatedMemory(usedMemory);
    runtime->TryCallGC();

    JniLocalRef localInstance(instance);
    success = !localInstance.IsNull();

    if (success) {
        // ResolveClass already cached this exact (global) jclass under
        // fullClassName, so reuse it instead of a redundant FindClass lookup.
        objectManager->SetJavaClass(jsObject, generatedJavaClass);
        *jsThisProxy = objectManager->GetOrCreateProxy(javaObjectID, jsObject);
    } else {
        DEBUG_WRITE_FORCE("RegisterInstance failed with null new instance class: %s",
                          fullClassName.c_str());
    }


    return success;
}

jclass CallbackHandlers::ResolveClass(napi_env env, const string &baseClassName,
                                      const string &fullClassName,
                                      napi_value implementationObject, bool isInterface) {
    JEnv jEnv;
    jclass globalRefToGeneratedClass = jEnv.CheckForClassInCache(fullClassName);

    if (globalRefToGeneratedClass == nullptr) {

        // get needed arguments in order to load binding
        JniLocalRef javaBaseClassName(jEnv.NewStringUTF(baseClassName.c_str()));
        JniLocalRef javaFullClassName(jEnv.NewStringUTF(fullClassName.c_str()));

        jobjectArray methodOverrides = GetMethodOverrides(env, jEnv, implementationObject);

        jobjectArray implementedInterfaces = GetImplementedInterfaces(env, jEnv,
                                                                      implementationObject);

        auto runtime = Runtime::GetRuntime(env);

        // create or load generated binding (java class)
        jclass generatedClass = (jclass) jEnv.CallObjectMethod(runtime->GetJavaRuntime(),
                                                               RESOLVE_CLASS_METHOD_ID,
                                                               (jstring) javaBaseClassName,
                                                               (jstring) javaFullClassName,
                                                               methodOverrides,
                                                               implementedInterfaces,
                                                               isInterface);

        globalRefToGeneratedClass = jEnv.InsertClassIntoCache(fullClassName, generatedClass);

        jEnv.DeleteGlobalRef(methodOverrides);
        jEnv.DeleteGlobalRef(implementedInterfaces);
    }

    return globalRefToGeneratedClass;
}

// Called by ExtendMethodCallback when extending a class
string CallbackHandlers::ResolveClassName(napi_env env, jclass &clazz) {
    auto runtime = Runtime::GetRuntime(env);
    auto objectManager = runtime->GetObjectManager();
    auto className = objectManager->GetClassName(clazz);
    return className;
}

napi_value CallbackHandlers::GetArrayElement(napi_env env, napi_value array,
                                             uint32_t index, const string &arraySignature,
                                             ObjectManager *objectManager, jobject arrayObject) {
    return arrayElementAccessor.GetArrayElement(env, array, index, arraySignature,
                                                objectManager, arrayObject);
}

void CallbackHandlers::SetArrayElement(napi_env env, napi_value array,
                                       uint32_t index,
                                       const string &arraySignature, napi_value value,
                                       ObjectManager *objectManager, jobject arrayObject) {

    arrayElementAccessor.SetArrayElement(env, array, index, arraySignature, value,
                                         objectManager, arrayObject);
}

napi_value CallbackHandlers::GetJavaField(napi_env env, napi_value caller,
                                          FieldCallbackData *fieldData,
                                          ObjectManager *objectManager,
                                          JniLocalRef targetJavaObject) {
    return fieldAccessor.GetJavaField(env, caller, fieldData, objectManager,
                                      std::move(targetJavaObject));
}

void CallbackHandlers::SetJavaField(napi_env env, napi_value target,
                                    napi_value value, FieldCallbackData *fieldData,
                                    ObjectManager *objectManager,
                                    JniLocalRef targetJavaObject) {
    fieldAccessor.SetJavaField(env, target, value, fieldData, objectManager,
                               std::move(targetJavaObject));
}

void CallbackHandlers::AdjustAmountOfExternalAllocatedMemory(napi_env env) {
    auto runtime = Runtime::GetRuntime(env);
     runtime->AdjustAmountOfExternalAllocatedMemory();
     runtime->TryCallGC();
}

napi_value CallbackHandlers::CreateJSWrapper(napi_env env, jint javaObjectID,
                                             const string &typeName) {
    auto runtime = Runtime::GetRuntime(env);
    auto objectManager = runtime->GetObjectManager();

    return objectManager->CreateJSWrapper(javaObjectID, typeName);
}

// The two Collect* helpers below define which names take part in a binding.
// Content-keyed class names hash exactly these sets, so the static binding
// generator has to reproduce them from the bundle byte for byte -- a name that
// is collected here but not there (or the reverse) yields two different class
// names for one extend() site, which fails at runtime as LookedUpClassNotFound.
// Keeping the JNI arrays and the hash on one implementation is what makes that
// contract checkable in a single place.
vector<string>
CallbackHandlers::CollectImplementedInterfaceNames(napi_env env,
                                                   napi_value implementationObject) {
    vector<string> interfaceNames;

    if (implementationObject == nullptr || napi_util::is_undefined(env, implementationObject)) {
        return interfaceNames;
    }

    napi_status status;
    napi_value prop;
    NAPI_GUARD(napi_get_named_property(env, implementationObject, "interfaces", &prop)) {}
    bool isArray;
    NAPI_GUARD(napi_is_array(env, prop, &isArray)) {}

    if (isArray) {
        uint32_t length;
        NAPI_GUARD(napi_get_array_length(env, prop, &length)) {}

        for (uint32_t j = 0; j < length; j++) {
            napi_value element;
            NAPI_GUARD(napi_get_element(env, prop, j, &element)) {}

            if (napi_util::is_object(env, element)) {
                auto node = MetadataNode::GetTypeMetadataName(env, element);

                node = Util::ReplaceAll(node, std::string("/"), std::string("."));

                interfaceNames.push_back(node);
            }
        }
    }

    return interfaceNames;
}

vector<string>
CallbackHandlers::CollectMethodOverrideNames(napi_env env, napi_value implementationObject,
                                             bool functionsOnly) {
    vector<string> methodNames;

    if (implementationObject == nullptr || napi_util::is_undefined(env, implementationObject)) {
        return methodNames;
    }

    napi_status status;
    napi_value propNames;

    NAPI_GUARD(napi_get_all_property_names(env, implementationObject, napi_key_own_only,
                                napi_key_all_properties, napi_key_numbers_to_strings, &propNames)) {}

    uint32_t length;
    NAPI_GUARD(napi_get_array_length(env, propNames, &length)) {}

    for (uint32_t i = 0; i < length; i++) {
        napi_value element;
        NAPI_GUARD(napi_get_element(env, propNames, i, &element)) {}
        auto name = ArgConverter::ConvertToString(env, element);

        if (name == "super") {
            continue;
        }

        // Runtime bookkeeping stamped onto the implementation object, not
        // something the user wrote. napi_key_all_properties returns
        // non-enumerable properties too, so these have to be filtered by name.
        if (name == EXTEND_CTOR_CACHE_KEY || name == CLASS_IMPLEMENTATION_OBJECT) {
            continue;
        }

        // Written onto the prototype by ts_helpers' __extends before it defers
        // to extend(), so every TypeScript-transpiled subclass carries them.
        // They are invisible to the static binding generator, which reads the
        // class body from source -- hashing them put the two sides permanently
        // out of step and sent every such class down the on-device dex path.
        if (name == PROP_KEY_TS_PARENT || name == PROP_KEY_TS_CHILD) {
            continue;
        }

        if (!functionsOnly) {
            // Hashing, not binding. The generator reads the implementation object
            // out of the bundle, where it cannot tell a function from any other
            // value -- `{ foo: someIdentifier }` is a method it must assume, and
            // a statically-typed guess either way would disagree with what this
            // enumeration sees. Taking every name instead makes the two sides
            // agree by construction on everything the generator can parse.
            //
            // The three exclusions below are the names the generator provably
            // never puts in the method field: `super` and `constructor` are
            // artifacts of how the implementation object is built (ts_helpers
            // extends with the class prototype, which always carries a
            // constructor), and an array-valued `interfaces` is routed to its own
            // field instead.
            if (name == "constructor") {
                continue;
            }

            string lowered = name;
            std::transform(lowered.begin(), lowered.end(), lowered.begin(),
                           [](unsigned char c) { return std::tolower(c); });

            napi_value value;
            NAPI_GUARD(napi_get_property(env, implementationObject, element, &value)) {}
            bool valueIsArray = false;
            NAPI_GUARD(napi_is_array(env, value, &valueIsArray)) {}
            if (lowered == "interfaces" && valueIsArray) {
                continue;
            }

            methodNames.push_back(name);
            continue;
        }

        napi_value method;
        NAPI_GUARD(napi_get_property(env, implementationObject, element, &method)) {}

        if (napi_util::is_of_type(env, method, napi_function)) {
            methodNames.push_back(name);
        }
    }

    return methodNames;
}

jobjectArray
CallbackHandlers::GetImplementedInterfaces(napi_env env, JEnv &jEnv,
                                           napi_value implementationObject) {
    auto names = CollectImplementedInterfaceNames(env, implementationObject);

    vector<jstring> interfacesToImplement;
    interfacesToImplement.reserve(names.size());
    for (const auto &name: names) {
        interfacesToImplement.push_back(jEnv.NewStringUTF(name.c_str()));
    }

    int interfacesCount = interfacesToImplement.size();

    jobjectArray implementedInterfaces = CallbackHandlers::GetJavaStringArray(jEnv,
                                                                              interfacesCount);
    for (int i = 0; i < interfacesCount; i++) {
        jEnv.SetObjectArrayElement(implementedInterfaces, i, interfacesToImplement[i]);
    }

    for (int i = 0; i < interfacesCount; i++) {
        jEnv.DeleteLocalRef(interfacesToImplement[i]);
    }

    return implementedInterfaces;
}

jobjectArray
CallbackHandlers::GetMethodOverrides(napi_env env, JEnv &jEnv, napi_value implementationObject) {
    auto names = CollectMethodOverrideNames(env, implementationObject, /* functionsOnly */ true);

    vector<jstring> methodNames;
    methodNames.reserve(names.size());
    for (const auto &name: names) {
        methodNames.push_back(jEnv.NewStringUTF(name.c_str()));
    }

    int methodCount = methodNames.size();

    jobjectArray methodOverrides = CallbackHandlers::GetJavaStringArray(jEnv, methodCount);
    for (int i = 0; i < methodCount; i++) {
        jEnv.SetObjectArrayElement(methodOverrides, i, methodNames[i]);
    }

    for (int i = 0; i < methodCount; i++) {
        jEnv.DeleteLocalRef(methodNames[i]);
    }

    return methodOverrides;
}

napi_value CallbackHandlers::RunOnMainThreadCallback(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)) { return nullptr; }

    assert(argc == 1);
    assert(napi_util::is_of_type(env, args[0], napi_function));

    uint64_t key = ++count_;
    bool inserted;

    std::tie(std::ignore, inserted) = cache_.try_emplace(key, env, args[0]);
    assert(inserted && "Main thread callback ID should not be duplicated");

    auto value = Callback(key);
    auto size = sizeof(Callback);
    auto wrote = write(Runtime::GetWriter(), &value, size);



    return nullptr;
}

int CallbackHandlers::RunOnMainThreadFdCallback(int fd, int events, void *data) {
    struct Callback value;
    auto size = sizeof(Callback);
    ssize_t nr = read(fd, &value, sizeof(value));

    auto key = value.id_;

    auto it = cache_.find(key);
    if (it == cache_.end()) {
        return 1;
    }

    napi_env env = it->second.env_;
    napi_ref callback_ref = it->second.callback_;

    NapiScope scope(env);

    napi_value cb = napi_util::get_ref_value(env, callback_ref);

    napi_status status;
    napi_value global;
    NAPI_GUARD(napi_get_global(env, &global)) {}

    cache_.erase(it);

    napi_value result;
    NAPI_GUARD(napi_call_function(env, global, cb, 0, nullptr, &result)) {}

    if (status != napi_ok) {
        napi_throw_error(env, nullptr, "Error calling JavaScript callback");
    }


    return 1;
}

napi_value CallbackHandlers::LogMethodCallback(napi_env env, napi_callback_info info) {
    size_t argc = 1;
    napi_value args[1];
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)) { return nullptr; }

    try {
        if (argc > 0) {
            napi_valuetype valuetype;
            NAPI_GUARD(napi_typeof(env, args[0], &valuetype)) { return nullptr; }
            if (valuetype == napi_string) {
                size_t str_size;
                NAPI_GUARD(napi_get_value_string_utf8(env, args[0], nullptr, 0, &str_size)) { return nullptr; }
                std::string message(str_size + 1, '\0');
                NAPI_GUARD(napi_get_value_string_utf8(env, args[0], &message[0], str_size + 1, &str_size)) { return nullptr; }
                DEBUG_WRITE("%s", message.c_str());
            }
        }
    }
    catch (NativeScriptException &e) {
        e.ReThrowToNapi(env);
    }
    catch (std::exception &e) {
        std::stringstream ss;
        ss << "Error: c++ exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    }
    catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }

    return nullptr;
}

napi_value CallbackHandlers::DrainMicrotaskCallback(napi_env env, napi_callback_info info) {
    js_execute_pending_jobs(env);
    return nullptr;
}

napi_value CallbackHandlers::TimeCallback(napi_env env, napi_callback_info info) {
    auto nano = std::chrono::time_point_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now());
    double duration = nano.time_since_epoch().count();
    napi_value result;
    napi_status status;
    NAPI_GUARD(napi_create_double(env, duration, &result)) { return nullptr; }
    return result;
}

napi_value
CallbackHandlers::ReleaseNativeCounterpartCallback(napi_env env, napi_callback_info info) {
    NAPI_CALLBACK_BEGIN_VARGS_FAST(8)

    if (argc != 1) {
        napi_throw_error(env, "0", "Unexpected arguments count!");
        return napi_util::undefined(env);
    }

    if (!napi_util::is_of_type(env, argv[0], napi_object)) {
        napi_throw_error(env, "0", "Argument is not an object!");
        return napi_util::undefined(env);
    }


    Runtime::GetRuntime(env)->GetObjectManager()->ReleaseNativeObject(env, argv[0]);
    return napi_util::undefined(env);
}

namespace {
const char *const kCallbackThreadProperty = "__nativeScriptCallbackThread";
std::atomic<bool> s_nonBlockingUsed{false};
}

napi_value CallbackHandlers::NonBlockingCallback(napi_env env, napi_callback_info info) {
    NAPI_CALLBACK_BEGIN_VARGS_FAST(1)

    if (argc < 1 || !napi_util::is_of_type(env, argv[0], napi_function)) {
        napi_throw_type_error(env, nullptr, "__nonBlocking expects a function.");
        return nullptr;
    }

    napi_value mode;
    napi_create_string_utf8(env, "nonBlocking", NAPI_AUTO_LENGTH, &mode);
    napi_property_descriptor desc = {kCallbackThreadProperty, nullptr, nullptr, nullptr,
                                     nullptr, mode,
                                     (napi_property_attributes) (napi_writable | napi_configurable),
                                     nullptr};
    napi_define_properties(env, argv[0], 1, &desc);
    s_nonBlockingUsed.store(true, std::memory_order_relaxed);
    return argv[0];
}

void CallbackHandlers::RegisterNonBlockingMethods(napi_env env, napi_value implementationObject,
                                                  int javaObjectID) {
    if (!s_nonBlockingUsed.load(std::memory_order_relaxed) ||
        napi_util::is_null_or_undefined(env, implementationObject)) {
        return;
    }

    vector<string> nonBlocking;
    for (const auto &name: CollectMethodOverrideNames(env, implementationObject, true)) {
        napi_value method;
        if (napi_get_named_property(env, implementationObject, name.c_str(), &method) != napi_ok ||
            !napi_util::is_of_type(env, method, napi_function)) {
            continue;
        }
        napi_value mode;
        if (napi_get_named_property(env, method, kCallbackThreadProperty, &mode) == napi_ok &&
            napi_util::is_of_type(env, mode, napi_string) &&
            ArgConverter::ConvertToString(env, mode) == "nonBlocking") {
            nonBlocking.push_back(name);
        }
    }
    if (nonBlocking.empty()) {
        return;
    }

    JEnv jEnv;
    jobjectArray names = GetJavaStringArray(jEnv, (int) nonBlocking.size());
    for (size_t i = 0; i < nonBlocking.size(); i++) {
        JniLocalRef name(jEnv.NewStringUTF(nonBlocking[i].c_str()));
        jEnv.SetObjectArrayElement(names, (jsize) i, name);
    }
    jEnv.CallVoidMethod(Runtime::GetRuntime(env)->GetJavaRuntime(),
                        REGISTER_NON_BLOCKING_METHODS_ID, javaObjectID, names);
    jEnv.DeleteGlobalRef(names);
}

void CallbackHandlers::validateProvidedArgumentsLength(napi_env env, napi_callback_info info,
                                                       int expectedSize) {
    size_t argc = 0;
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, nullptr, nullptr, nullptr)) {}
    if ((int) argc != expectedSize) {
        throw NativeScriptException("Unexpected arguments count!");
    }
}

napi_value
CallbackHandlers::DumpReferenceTablesMethodCallback(napi_env env, napi_callback_info info) {
    DumpReferenceTablesMethod();
    return nullptr;
}

void CallbackHandlers::DumpReferenceTablesMethod() {
    try {
        JEnv jEnv;
        jclass vmDbgClass = jEnv.FindClass("dalvik/system/VMDebug");
        if (vmDbgClass != nullptr) {
            jmethodID mid = jEnv.GetStaticMethodID(vmDbgClass, "dumpReferenceTables", "()V");
            if (mid != 0) {
                jEnv.CallStaticVoidMethod(vmDbgClass, mid);
            }
        }
    }
    catch (NativeScriptException &e) {
        // e.ReThrowToNapi(env);
    }
    catch (std::exception e) {
        stringstream ss;
        ss << "Error: c++ exception: " << e.what() << endl;
        NativeScriptException nsEx(ss.str());
        // nsEx.ReThrowToV8();
    }
    catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        // nsEx.ReThrowToV8();
    }
}

napi_value
CallbackHandlers::EnableVerboseLoggingMethodCallback(napi_env env, napi_callback_info info) {
    try {
        tns::LogEnabled = true;
        JEnv jEnv;
        jEnv.CallVoidMethod(Runtime::GetRuntime(env)->GetJavaRuntime(),
                            ENABLE_VERBOSE_LOGGING_METHOD_ID);
    }
    catch (NativeScriptException &e) {
        // e.ReThrowToNapi(env);
    }
    catch (std::exception e) {
        stringstream ss;
        ss << "Error: c++ exception: " << e.what() << endl;
        NativeScriptException nsEx(ss.str());
        // nsEx.ReThrowToV8();
    }
    catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        // nsEx.ReThrowToV8();
    }
    return nullptr;
}

napi_value
CallbackHandlers::DisableVerboseLoggingMethodCallback(napi_env env, napi_callback_info info) {
    try {
        tns::LogEnabled = false;
        JEnv jEnv;
        jEnv.CallVoidMethod(Runtime::GetRuntime(env)->GetJavaRuntime(),
                            DISABLE_VERBOSE_LOGGING_METHOD_ID);
    }
    catch (NativeScriptException &e) {
        // e.ReThrowToNapi(env);
    }
    catch (std::exception e) {
        stringstream ss;
        ss << "Error: c++ exception: " << e.what() << endl;
        NativeScriptException nsEx(ss.str());
        // nsEx.ReThrowToV8();
    }
    catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        // nsEx.ReThrowToV8();
    }
    return nullptr;
}

napi_value CallbackHandlers::ExitMethodCallback(napi_env env, napi_callback_info info) {
    NAPI_CALLBACK_BEGIN(1);
    auto msg = ArgConverter::ConvertToString(env, argv[0]);
    DEBUG_WRITE_FATAL("FORCE EXIT: %s", msg.c_str());
    exit(-1);
    return nullptr;
}

void CallbackHandlers::CreateGlobalCastFunctions(napi_env env) {
    napi_value global;
    napi_status status;
    NAPI_GUARD(napi_get_global(env, &global)) { return; }
    castFunctions.CreateGlobalCastFunctions(env, global);
}

vector<string> CallbackHandlers::GetTypeMetadata(const string &name, int index) {
    JEnv env;

    string canonicalName = Util::ConvertFromJniToCanonicalName(name);

    JniLocalRef className(env.NewStringUTF(canonicalName.c_str()));
    jint idx = index;

    JniLocalRef pubApi(
            env.CallStaticObjectMethod(RUNTIME_CLASS, GET_TYPE_METADATA, (jstring) className, idx));

    jsize length = env.GetArrayLength(pubApi);

    assert(length > 0);

    vector<string> result;

    for (jsize i = 0; i < length; i++) {
        JniLocalRef s(env.GetObjectArrayElement(pubApi, i));
        const char *pc = env.GetStringUTFChars(s, nullptr);
        result.push_back(string(pc));
        env.ReleaseStringUTFChars(s, pc);
    }

    return result;
}

napi_value CallbackHandlers::CallJSMethod(napi_env env, JNIEnv *_jEnv,
                                          napi_value jsObject, jclass claz, const JSMethodCache::MethodName &methodName, int javaObjectId,
                                          const JavaCallArgs &args) {
    JEnv jEnv(_jEnv);
    napi_status status;
    napi_value result;
    napi_value method;

#ifndef __HERMES__
    auto runtime = Runtime::GetRuntime(env);
    method = runtime->js_method_cache->getCachedMethod(javaObjectId, methodName.id);
    if (!method) {
#endif
        NAPI_GUARD(napi_get_property(env, jsObject, napi_util::get_ref_value(env, methodName.value), &method)) {}
#ifndef __HERMES__
        if (napi_util::is_of_type(env, method, napi_function)) {
            runtime->js_method_cache->cacheMethod(javaObjectId, methodName.id, method);
        }
    }
#endif

    if (method == nullptr || !napi_util::is_of_type(env, method, napi_function)) {
        stringstream ss;
        ss << "Cannot find method '" << methodName.name << "' implementation";
        throw NativeScriptException(ss.str());
    } else {
        DEBUG_WRITE("Calling JS Method %s", methodName.name.c_str());

        bool exceptionPending;
        NAPI_GUARD(napi_is_exception_pending(env, &exceptionPending)) {}

        int argc = args.count;
        if (argc > 0) {
            napi_value* jsArgs = nullptr;
            napi_value stack_args[8];
            if (argc <= 8) {
                jsArgs = stack_args;
            } else {
#ifdef USE_MIMALLOC
                jsArgs = (napi_value *) mi_malloc(sizeof(napi_value) * argc);
#else
                jsArgs = (napi_value *) malloc(sizeof(napi_value) * argc);
#endif
            }
            ArgConverter::ConvertJavaArgsToJsArgs(env, args, argc, jsArgs);
            NAPI_GUARD(napi_call_function(env, jsObject, method, argc, jsArgs, &result)) {}

            if (argc > 8) {
#ifdef USE_MIMALLOC
                mi_free(jsArgs);
#else
                free(jsArgs);
#endif
            }
        } else {
            NAPI_GUARD(napi_call_function(env, jsObject, method, 0, nullptr, &result)) {}
        }

        if (!exceptionPending) {
            NAPI_GUARD(napi_is_exception_pending(env, &exceptionPending)) {}
            if (exceptionPending) {
                napi_value error;
                NAPI_GUARD(napi_get_and_clear_last_exception(env, &error)) {}
                throw NativeScriptException(env, error, "Error calling js method: " + methodName.name);
            }
        }
    }


    return result;
}

napi_value CallbackHandlers::FindClass(napi_env env, const char *name) {
    napi_value clazz = nullptr;
    JEnv jEnv;
    jclass javaClass = jEnv.FindClass(name);
    if (jEnv.ExceptionCheck() == JNI_FALSE) {
        auto runtime = Runtime::GetRuntime(env);
        auto objectManager = runtime->GetObjectManager();

        clazz = objectManager->GetOrCreateJSWrapper(javaClass);
    }
    return clazz;
}

int CallbackHandlers::GetArrayLength(napi_env env, napi_value arr) {
    auto runtime = Runtime::GetRuntime(env);
    auto objectManager = runtime->GetObjectManager();

    JEnv jEnv;

    auto javaArr = objectManager->GetJavaObjectByJsObjectFast(arr);

    auto length = jEnv.GetArrayLength(javaArr);

    return length;
}

jobjectArray CallbackHandlers::GetJavaStringArray(JEnv &jEnv, int length) {
    if (length > CallbackHandlers::MAX_JAVA_STRING_ARRAY_LENGTH) {
        stringstream ss;
        ss << "You are trying to override more methods than the limit of "
           << CallbackHandlers::MAX_JAVA_STRING_ARRAY_LENGTH;
        throw NativeScriptException(ss.str());
    }

    JniLocalRef tmpArr(jEnv.NewObjectArray(length, JAVA_LANG_STRING, nullptr));
    return (jobjectArray) jEnv.NewGlobalRef(tmpArr);
}

CallbackHandlers::func_AChoreographer_getInstance AChoreographer_getInstance_;

CallbackHandlers::func_AChoreographer_postFrameCallback AChoreographer_postFrameCallback_;
CallbackHandlers::func_AChoreographer_postFrameCallbackDelayed AChoreographer_postFrameCallbackDelayed_;

CallbackHandlers::func_AChoreographer_postFrameCallback64 AChoreographer_postFrameCallback64_;
CallbackHandlers::func_AChoreographer_postFrameCallbackDelayed64 AChoreographer_postFrameCallbackDelayed64_;

void CallbackHandlers::PostCallback(napi_env env, napi_callback_info info,
                                    CallbackHandlers::FrameCallbackCacheEntry *entry) {
    size_t argc = 2;
    napi_value args[2];
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)) { return; }

    ALooper_prepare(0);
    auto instance = AChoreographer_getInstance_();
    napi_value delay = args[1];
    napi_valuetype delayType;
    NAPI_GUARD(napi_typeof(env, delay, &delayType)) { return; }

    if (android_get_device_api_level() >= 29) {
        if (delayType == napi_number) {
            uint32_t delayValue;
            NAPI_GUARD(napi_get_value_uint32(env, delay, &delayValue)) { return; }
            AChoreographer_postFrameCallbackDelayed64_(instance, entry->frameCallback64_, entry,
                                                       delayValue);
        } else {
            AChoreographer_postFrameCallback64_(instance, entry->frameCallback64_, entry);
        }
    } else {
        if (delayType == napi_number) {
            int64_t delayValue;
            NAPI_GUARD(napi_get_value_int64(env, delay, &delayValue)) { return; }
            AChoreographer_postFrameCallbackDelayed_(instance, entry->frameCallback_, entry,
                                                     static_cast<long>(delayValue));
        } else {
            AChoreographer_postFrameCallback_(instance, entry->frameCallback_, entry);
        }
    }
}

napi_value CallbackHandlers::PostFrameCallback(napi_env env, napi_callback_info info) {
    if (android_get_device_api_level() >= 24) {
        InitChoreographer();

        napi_status status;
        size_t argc = 2;
        napi_value args[2];
        NAPI_GUARD(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)) { return nullptr; }

        if (argc < 1) {
            napi_throw_type_error(env, nullptr, "Frame callback argument is not a function");
            return nullptr;
        }

        napi_valuetype argType;
        NAPI_GUARD(napi_typeof(env, args[0], &argType)) { return nullptr; }
        if (argType != napi_function) {
            napi_throw_type_error(env, nullptr, "Frame callback argument is not a function");
            return nullptr;
        }

        napi_value func = args[0];

        napi_value idKey;
        NAPI_GUARD(napi_create_string_utf8(env, "_postFrameCallbackId", NAPI_AUTO_LENGTH, &idKey)) { return nullptr; }

        napi_value pId;
        NAPI_GUARD(napi_get_property(env, func, idKey, &pId)) { return nullptr; }

        napi_valuetype pIdType;
        NAPI_GUARD(napi_typeof(env, pId, &pIdType)) { return nullptr; }
        if (pIdType == napi_number) {
            int32_t id;
            NAPI_GUARD(napi_get_value_int32(env, pId, &id)) { return nullptr; }
            auto cb = frameCallbackCache_.find(id);
            if (cb != frameCallbackCache_.end()) {
                bool shouldReschedule = !cb->second.isScheduled();
                cb->second.markScheduled();
                if (shouldReschedule) {
                    PostCallback(env, info, &cb->second);
                }
                return nullptr;
            }
        }

        uint64_t key = ++frameCallbackCount_;

        napi_value keyValue;
        NAPI_GUARD(napi_create_int64(env, key, &keyValue)) { return nullptr; }
        NAPI_GUARD(napi_set_property(env, func, idKey, keyValue)) {}

        auto [val, inserted] = frameCallbackCache_.try_emplace(key, env, func, key);
        assert(inserted && "Frame callback ID should not be duplicated");

        val->second.markScheduled();
        PostCallback(env, info, &val->second);

    }
    return nullptr;
}

napi_value CallbackHandlers::RemoveFrameCallback(napi_env env, napi_callback_info info) {
    if (android_get_device_api_level() >= 24) {
        InitChoreographer();

        napi_status status;
        size_t argc = 1;
        napi_value args[1];
        NAPI_GUARD(napi_get_cb_info(env, info, &argc, args, nullptr, nullptr)) { return nullptr; }

        if (argc < 1) {
            napi_throw_type_error(env, nullptr, "Frame callback argument is not a function");
            return nullptr;
        }

        napi_valuetype argType;
        NAPI_GUARD(napi_typeof(env, args[0], &argType)) { return nullptr; }
        if (argType != napi_function) {
            napi_throw_type_error(env, nullptr, "Frame callback argument is not a function");
            return nullptr;
        }

        napi_value func = args[0];

        napi_value idKey;
        NAPI_GUARD(napi_create_string_utf8(env, "_postFrameCallbackId", NAPI_AUTO_LENGTH, &idKey)) { return nullptr; }

        napi_value pId;
        NAPI_GUARD(napi_get_property(env, func, idKey, &pId)) { return nullptr; }

        if (pId != nullptr && napi_util::is_of_type(env, pId, napi_number)) {
            int32_t id;
            NAPI_GUARD(napi_get_value_int32(env, pId, &id)) { return nullptr; }
            auto cb = frameCallbackCache_.find(id);
            if (cb != frameCallbackCache_.end()) {
                cb->second.markRemoved();
            }
        }
    }
    return nullptr;
}

void CallbackHandlers::InitChoreographer() {
    if (AChoreographer_getInstance_ == nullptr) {
        void *lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (lib != nullptr) {
            AChoreographer_getInstance_ = reinterpret_cast<func_AChoreographer_getInstance>(
                    dlsym(lib, "AChoreographer_getInstance"));
            AChoreographer_postFrameCallback_ = reinterpret_cast<func_AChoreographer_postFrameCallback>(
                    dlsym(lib, "AChoreographer_postFrameCallback"));
            AChoreographer_postFrameCallbackDelayed_ = reinterpret_cast<func_AChoreographer_postFrameCallbackDelayed>(
                    dlsym(lib, "AChoreographer_postFrameCallbackDelayed"));

            assert(AChoreographer_getInstance_);
            assert(AChoreographer_postFrameCallback_);
            assert(AChoreographer_postFrameCallbackDelayed_);

            if (android_get_device_api_level() >= 29) {
                AChoreographer_postFrameCallback64_ = reinterpret_cast<func_AChoreographer_postFrameCallback64>(
                        dlsym(lib, "AChoreographer_postFrameCallback64"));
                AChoreographer_postFrameCallbackDelayed64_ = reinterpret_cast<func_AChoreographer_postFrameCallbackDelayed64>(
                        dlsym(lib, "AChoreographer_postFrameCallbackDelayed64"));

                assert(AChoreographer_postFrameCallback64_);
                assert(AChoreographer_postFrameCallbackDelayed64_);
            }
        }
    }
}

void CallbackHandlers::RemoveEnvEntries(napi_env env) {
    for (auto it = cache_.begin(); it != cache_.end();) {
        if (it->second.env_ == env) {
            it = cache_.erase(it);
        } else {
            ++it;
        }
    }

    for (auto it = frameCallbackCache_.begin(); it != frameCallbackCache_.end();) {
        if (it->second.env == env) {
            it = frameCallbackCache_.erase(it);
        } else {
            ++it;
        }
    }
}

// Worker

napi_value CallbackHandlers::NewThreadCallback(napi_env env, napi_callback_info info) {
    try {
        NAPI_CALLBACK_BEGIN_VARGS_FAST(8)

        napi_value newTarget;
        NAPI_GUARD(napi_get_new_target(env, info, &newTarget)) { return nullptr; }
        if (napi_util::is_null_or_undefined(env, newTarget)) {
            throw NativeScriptException("Worker should be called as a constructor!");
        }

        if (argc != 1) {
            throw NativeScriptException(
                    "Worker should be called with one parameter (name of file to run) or a URL/URL OBJECT to the file");
        }

        napi_valuetype value_type;
        NAPI_GUARD(napi_typeof(env, argv[0], &value_type)) { return nullptr; }

        if (value_type != napi_string && value_type != napi_object) {
            throw NativeScriptException(
                    "Worker should be called with one parameter (name of file to run) or a URL/URL OBJECT to the file");
        }

        napi_value workerFilePath;
        std::string baseurl_str;
        if (value_type == napi_object) {
            NAPI_GUARD(napi_get_named_property(env, argv[0], "href", &workerFilePath)) { return nullptr; }
            if (napi_util::is_null_or_undefined(env, workerFilePath)) {
                throw NativeScriptException(
                        "Worker should be called with one parameter (name of file to run) or a URL to the file");
            }
        } else {
            workerFilePath = argv[0];
        }



        napi_value global;
        NAPI_GUARD(napi_get_global(env, &global)) {}

        auto frames = tns::BuildStacktraceFrames(env, nullptr, 1);
        string currentExecutingScriptNameStr =
                frames.size() < 3 ? frames[0].filename : frames[2].filename;

        auto lastForwardSlash = currentExecutingScriptNameStr.find_last_of("/");
        auto currentDir = currentExecutingScriptNameStr.substr(0, lastForwardSlash + 1);
        std::string fileSchema("file://");
        if (currentDir.compare(0, fileSchema.length(), fileSchema) == 0) {
            currentDir = currentDir.substr(fileSchema.length());
        }

        std::string workerPath = ArgConverter::ConvertToString(env, workerFilePath);

        if (workerPath.compare(0, fileSchema.length(), fileSchema) == 0) {
            workerPath = workerPath.substr(fileSchema.length());
            auto workerPathPrefix = workerPath.substr(0, 1) == "/" ? "~" : "~/";
            workerPath = workerPathPrefix  + workerPath;
        }

        DEBUG_WRITE("Worker Path: %s, Current Dir: %s", workerPath.c_str(), currentDir.c_str());



        // Will throw if path is invalid or doesn't exist
        ModuleInternal::CheckFileExists(env, workerPath, currentDir);

        // Resolve the JNI handles used by the worker thread bootstrap while we
        // are still on the parent (main, for the first worker) thread.
        WorkerWrapper::EnsureJniCached();

        auto workerId = WorkerWrapper::NextWorkerId();
        napi_value workerIdValue;
        NAPI_GUARD(napi_create_int32(env, workerId, &workerIdValue)) { return nullptr; }
        NAPI_GUARD(napi_set_named_property(env, jsThis, "workerId", workerIdValue)) { return nullptr; }

        DEBUG_WRITE("Called Worker constructor id=%d", workerId);

        // THREAD_PRIORITY_BACKGROUND (android.os.Process) == 10
        const int kThreadPriorityBackground = 10;
        auto wrapper = std::make_shared<WorkerWrapper>(env, workerId, workerPath, currentDir,
                                                       kThreadPriorityBackground, jsThis);
        WorkerWrapper::Insert(workerId, wrapper);
        wrapper->Start();

        napi_value stack;
        napi_value error;
        napi_value empty;
        NAPI_GUARD(napi_create_string_utf8(env, "",0,  &empty)) {}
        NAPI_GUARD(napi_create_error(env, empty, empty, &error)) {}
        NAPI_GUARD(napi_get_named_property(env, error, "stack", &stack)) {}
        NAPI_GUARD(napi_set_named_property(env, jsThis, "__stack__", stack)) {}

        return jsThis;
    } catch (NativeScriptException &e) {
        e.ReThrowToNapi(env);
    } catch (std::exception e) {
        std::stringstream ss;
        ss << "Error: c exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c exception!"));
        nsEx.ReThrowToNapi(env);
    }

    return nullptr;
}

napi_value
CallbackHandlers::WorkerObjectPostMessageCallback(napi_env env, napi_callback_info info) {
    NAPI_CALLBACK_BEGIN_VARGS_FAST(2)

    try {
        if (argc != 1) {
            NativeScriptException exception(
                    "Failed to execute 'postMessage' on 'Worker': 1 argument required.");
            throw exception;
        }

        napi_value isTerminated;
        NAPI_GUARD(napi_get_named_property(env, jsThis, "isTerminated", &isTerminated)) {}
        if (!napi_util::is_null_or_undefined(env, isTerminated)) {
            bool terminated;
            NAPI_GUARD(napi_get_value_bool(env, isTerminated, &terminated)) {}
            if (terminated) {
                return nullptr;
            }
        }

        std::string msg = tns::JsonStringifyObject(env, argv[0], false);

        // get worker's ID that is associated with this Worker object
        napi_value jsId;
        NAPI_GUARD(napi_get_named_property(env, jsThis, "workerId", &jsId)) {}
        auto id = napi_util::get_int32(env, jsId);

        auto wrapper = WorkerWrapper::GetById(id);
        if (wrapper != nullptr) {
            wrapper->PostMessage(std::make_shared<worker::Message>(
                    worker::Message::MakeData(std::move(msg))));
        }

        DEBUG_WRITE(
                "MAIN: WorkerObjectPostMessageCallback called postMessage on Worker object(id=%d)",
                id);
    } catch (NativeScriptException &ex) {
        ex.ReThrowToNapi(env);
    } catch (std::exception e) {
        stringstream ss;
        ss << "Error: c++ exception: " << e.what() << endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }
    return nullptr;
}

napi_value
CallbackHandlers::WorkerGlobalPostMessageCallback(napi_env env, napi_callback_info info) {
    NAPI_CALLBACK_BEGIN(1)

    try {
        if (argc != 1) {
            napi_throw_error(env, nullptr,
                             "Failed to execute 'postMessage' on WorkerGlobalScope: 1 argument required.");
            return nullptr;
        }

        bool pendingException;
        NAPI_GUARD(napi_is_exception_pending(env, &pendingException)) {}
        if (pendingException) {
            napi_value err;
            NAPI_GUARD(napi_get_and_clear_last_exception(env, &err)) {}
            CallWorkerScopeOnErrorHandle(env, err);
        }

        napi_value objToStringify = argv[0];
        std::string msg = tns::JsonStringifyObject(env, objToStringify, false);

        auto wrapper = WorkerWrapper::FromEnv(env);
        if (wrapper != nullptr) {
            wrapper->PostMessageToParent(std::make_shared<worker::Message>(
                    worker::Message::MakeData(std::move(msg))));
        }

        DEBUG_WRITE("WORKER: WorkerGlobalPostMessageCallback called.");
    } catch (NativeScriptException &ex) {
        ex.ReThrowToNapi(env);
    } catch (std::exception e) {
        std::stringstream ss;
        ss << "Error: c++ exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }

    return nullptr;
}

napi_value CallbackHandlers::WorkerObjectTerminateCallback(napi_env env, napi_callback_info info) {
    size_t argc = 0;
    napi_value thiz;
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, nullptr, &thiz, nullptr)) { return nullptr; }

    DEBUG_WRITE("WORKER: WorkerObjectTerminateCallback called.");

    try {
        napi_value global;
        NAPI_GUARD(napi_get_global(env, &global)) {}

        napi_value jsId;
        NAPI_GUARD(napi_get_named_property(env, thiz, "workerId", &jsId)) {}

        int32_t id;
        NAPI_GUARD(napi_get_value_int32(env, jsId, &id)) {}

        napi_value isTerminated;
        NAPI_GUARD(napi_get_named_property(env, thiz, "isTerminated", &isTerminated)) {}
        if (!napi_util::is_null_or_undefined(env, isTerminated)) {
            bool terminated;
            NAPI_GUARD(napi_get_value_bool(env, isTerminated, &terminated)) {}
            if (terminated) {
                return nullptr;
            }
        }

        napi_value trueValue;
        NAPI_GUARD(napi_get_boolean(env, true, &trueValue)) {}
        NAPI_GUARD(napi_set_named_property(env, thiz, "isTerminated", trueValue)) {}

        auto wrapper = WorkerWrapper::GetById(id);
        if (wrapper != nullptr) {
            wrapper->Terminate();
        }
    } catch (NativeScriptException &ex) {
        ex.ReThrowToNapi(env);
    } catch (std::exception e) {
        std::stringstream ss;
        ss << "Error: c++ exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }

    return nullptr;
}

napi_value CallbackHandlers::WorkerGlobalCloseCallback(napi_env env, napi_callback_info info) {
    size_t argc = 0;
    napi_value thiz;
    napi_status status;
    NAPI_GUARD(napi_get_cb_info(env, info, &argc, nullptr, &thiz, nullptr)) { return nullptr; }

    DEBUG_WRITE("WORKER: WorkerThreadCloseCallback called.");

    try {
        napi_value global;
        NAPI_GUARD(napi_get_global(env, &global)) {}

        napi_value isTerminated;
        NAPI_GUARD(napi_get_named_property(env, global, "isTerminating", &isTerminated)) {}
        if (!napi_util::is_null_or_undefined(env, isTerminated)) {
            bool terminated;
            NAPI_GUARD(napi_get_value_bool(env, isTerminated, &terminated)) {}
            if (terminated) {
                return nullptr;
            }
        }

        napi_value trueValue;
        NAPI_GUARD(napi_get_boolean(env, true, &trueValue)) {}
        NAPI_GUARD(napi_set_named_property(env, global, "isTerminating", trueValue)) {}

        napi_value callback;
        NAPI_GUARD(napi_get_named_property(env, global, "onclose", &callback)) {}
        if (napi_util::is_of_type(env, callback, napi_function)) {
            napi_value result;
            NAPI_GUARD(napi_call_function(env, global, callback, 0, nullptr, &result)) {}
        }

        bool pendingException;
        NAPI_GUARD(napi_is_exception_pending(env, &pendingException)) {}
        if (pendingException) {
            napi_value err;
            NAPI_GUARD(napi_get_and_clear_last_exception(env, &err)) {}
            CallWorkerScopeOnErrorHandle(env, err);
        }

        auto wrapper = WorkerWrapper::FromEnv(env);
        if (wrapper != nullptr) {
            wrapper->Close();
        }
    } catch (NativeScriptException &ex) {
        ex.ReThrowToNapi(env);
    } catch (std::exception e) {
        std::stringstream ss;
        ss << "Error: c++ exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }

    return napi_util::undefined(env);
}

void CallbackHandlers::CallWorkerScopeOnErrorHandle(napi_env env, napi_value error) {
    try {
        napi_status status;
        napi_value global;
        NAPI_GUARD(napi_get_global(env, &global)) {}

        napi_value callback;
        NAPI_GUARD(napi_get_named_property(env, global, "onerror", &callback)) {}

        napi_value message = nullptr;
        napi_value stack = nullptr;
        std::vector<JsStacktraceFrame> frames;
        if (napi_util::is_of_type(env, error, napi_object)) {
            frames = tns::BuildStacktraceFrames(env, error, 1);
            NAPI_GUARD(napi_get_named_property(env, error, "message", &message)) {}
            NAPI_GUARD(napi_get_named_property(env, error, "stack", &stack)) {}
        } else {
            NAPI_GUARD(napi_coerce_to_string(env, error, &message)) {}
            NAPI_GUARD(napi_create_string_utf8(env, "", 0, &stack)) {}
        }

        if (napi_util::is_of_type(env, callback, napi_function)) {
            napi_value args[1] = {error};
            napi_value result;
            NAPI_GUARD(napi_call_function(env, global, callback, 1, args, &result)) {}

            bool pendingException;
            NAPI_GUARD(napi_is_exception_pending(env, &pendingException)) {}
            if (pendingException) {
                napi_value perror = nullptr;
                napi_value pmessage = nullptr;
                napi_value pstack = nullptr;
                NAPI_GUARD(napi_get_and_clear_last_exception(env, &perror)) {}

                std::vector<JsStacktraceFrame> pframes;
                if (napi_util::is_of_type(env, perror, napi_object)) {
                    pframes = tns::BuildStacktraceFrames(env, perror, 1);
                    NAPI_GUARD(napi_get_named_property(env, perror, "message", &pmessage)) {}
                    NAPI_GUARD(napi_get_named_property(env, perror, "stack", &pstack)) {}
                } else {
                    NAPI_GUARD(napi_coerce_to_string(env, perror, &pmessage)) {}
                    NAPI_GUARD(napi_create_string_utf8(env, "", 0, &pstack)) {}
                }

                auto line = 0;
                std::string filename;
                if (!pframes.empty()) {
                    line = pframes[0].line;
                    filename = pframes[0].filename;
                }
                auto wrapper = WorkerWrapper::FromEnv(env);
                if (wrapper != nullptr) {
                    wrapper->PassUncaughtExceptionFromWorkerToParent(
                            ArgConverter::ConvertToString(env, pmessage),
                            filename,
                            ArgConverter::ConvertToString(env, pstack),
                            line);
                }
            } else if (!napi_util::is_null_or_undefined(env, result)) {
                bool handled = false;
                NAPI_GUARD(coerce::GetBool(env, result, &handled)) {}
                if (handled) {
                    return;
                }
            }
        }

        auto line = 0;
        std::string filename;
        if (!frames.empty()) {
            line = frames[0].line;
            filename = frames[0].filename;
        }
        auto wrapper = WorkerWrapper::FromEnv(env);
        if (wrapper != nullptr) {
            wrapper->PassUncaughtExceptionFromWorkerToParent(
                    ArgConverter::ConvertToString(env, message),
                    filename,
                    ArgConverter::ConvertToString(env, stack),
                    line);
        }


    } catch (NativeScriptException &ex) {
        ex.ReThrowToNapi(env);
    } catch (std::exception e) {
        std::stringstream ss;
        ss << "Error: c++ exception: " << e.what() << std::endl;
        NativeScriptException nsEx(ss.str());
        nsEx.ReThrowToNapi(env);
    } catch (...) {
        NativeScriptException nsEx(std::string("Error: c++ exception!"));
        nsEx.ReThrowToNapi(env);
    }
}

robin_hood::unordered_map<uint64_t, CallbackHandlers::CacheEntry> CallbackHandlers::cache_;
robin_hood::unordered_map<jclass, jfieldID> CallbackHandlers::jclass_to_runtimeId_cache;

robin_hood::unordered_map<uint64_t, CallbackHandlers::FrameCallbackCacheEntry> CallbackHandlers::frameCallbackCache_;

std::atomic_int64_t CallbackHandlers::count_ = {0};
std::atomic_uint64_t CallbackHandlers::frameCallbackCount_ = {0};

int CallbackHandlers::lastCallId = -1;
napi_value CallbackHandlers::lastCallValue = nullptr;

short CallbackHandlers::MAX_JAVA_STRING_ARRAY_LENGTH = 100;
jclass CallbackHandlers::RUNTIME_CLASS = nullptr;
jclass CallbackHandlers::JAVA_LANG_STRING = nullptr;
jfieldID CallbackHandlers::CURRENT_OBJECTID_FIELD_ID = nullptr;
jfieldID CallbackHandlers::CURRENT_OBJECTCLASS_FIELD_ID = nullptr;
jmethodID CallbackHandlers::RESOLVE_CLASS_METHOD_ID = nullptr;
jmethodID CallbackHandlers::REGISTER_CONSTRUCTED_INSTANCE_ID = nullptr;
jmethodID CallbackHandlers::REGISTER_NON_BLOCKING_METHODS_ID = nullptr;
jmethodID CallbackHandlers::GET_TYPE_METADATA = nullptr;
jmethodID CallbackHandlers::ENABLE_VERBOSE_LOGGING_METHOD_ID = nullptr;
jmethodID CallbackHandlers::DISABLE_VERBOSE_LOGGING_METHOD_ID = nullptr;

NumericCasts CallbackHandlers::castFunctions;

ArrayElementAccessor CallbackHandlers::arrayElementAccessor;
FieldAccessor CallbackHandlers::fieldAccessor;
