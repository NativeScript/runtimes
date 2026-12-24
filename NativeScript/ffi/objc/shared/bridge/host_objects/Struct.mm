class NativeApiStructObjectHostObject final : public HostObject {
 public:
  using PointerBackingValues =
      std::unordered_map<const void*, std::shared_ptr<Value>>;

  NativeApiStructObjectHostObject(
      std::shared_ptr<NativeApiBridge> bridge,
      std::shared_ptr<NativeApiAggregateInfo> info,
      const void* data = nullptr, bool ownsData = true,
      std::shared_ptr<std::vector<unsigned char>> storageOwner = nullptr,
      std::shared_ptr<Value> backingValue = nullptr,
      std::shared_ptr<PointerBackingValues> pointerBackingValues = nullptr)
      : bridge_(std::move(bridge)),
        info_(std::move(info)),
        ownedData_(std::move(storageOwner)),
        backingValue_(std::move(backingValue)),
        pointerBackingValues_(
            pointerBackingValues != nullptr
                ? std::move(pointerBackingValues)
                : std::make_shared<PointerBackingValues>()),
        ownsData_(ownsData) {
    size_t size = info_ != nullptr ? info_->size : 0;
    if (ownedData_ != nullptr) {
      data_ = const_cast<void*>(data);
      ownsData_ = false;
    } else if (ownsData_) {
      ownedData_ = std::make_shared<std::vector<unsigned char>>(size, 0);
      if (data != nullptr && size > 0) {
        std::memcpy(ownedData_->data(), data, size);
      }
      data_ = ownedData_->empty() ? nullptr : ownedData_->data();
    } else {
      data_ = const_cast<void*>(data);
    }
  }

  ~NativeApiStructObjectHostObject() override {
    if (bridge_ != nullptr) {
      bridge_->releaseOrAbandonValue(backingValue_);
      bridge_->releaseOrAbandonValue(pointerBackingValues_);
    }
  }

  void* data() const { return data_; }
  const std::shared_ptr<NativeApiBridge>& bridge() const { return bridge_; }
  std::shared_ptr<NativeApiAggregateInfo> info() const { return info_; }
  std::shared_ptr<std::vector<unsigned char>> storageOwner() const {
    return ownedData_;
  }
  std::shared_ptr<Value> backingValue() const { return backingValue_; }
  std::shared_ptr<PointerBackingValues> pointerBackingValues() const {
    return pointerBackingValues_;
  }

  Value get(Runtime& runtime, const PropNameID& name) override;
  NativeApiHostSetResult set(Runtime& runtime, const PropNameID& name, const Value& value) override;
  std::vector<PropNameID> getPropertyNames(Runtime& runtime) override;
#if !defined(TARGET_ENGINE_JSC) && !defined(TARGET_ENGINE_HERMES)
  bool hasEnumerableProperties() const override { return true; }
#endif

 private:
  std::shared_ptr<NativeApiBridge> bridge_;
  std::shared_ptr<NativeApiAggregateInfo> info_;
  std::shared_ptr<std::vector<unsigned char>> ownedData_;
  std::shared_ptr<Value> backingValue_;
  std::shared_ptr<PointerBackingValues> pointerBackingValues_;
  void* data_ = nullptr;
  bool ownsData_ = true;
};

#if defined(TARGET_ENGINE_JSC) || defined(TARGET_ENGINE_HERMES)
// Engines that cannot report host object properties as enumerable get a plain
// object with accessors instead.
#ifdef TARGET_ENGINE_JSC
using NativeApiNativeState = HostObject;
#endif

class NativeApiStructObjectState final : public NativeApiNativeState {
 public:
  explicit NativeApiStructObjectState(
      std::shared_ptr<NativeApiStructObjectHostObject> host)
      : host_(std::move(host)) {}

  std::shared_ptr<NativeApiStructObjectHostObject> host() const {
    return host_;
  }

 private:
  std::shared_ptr<NativeApiStructObjectHostObject> host_;
};

std::shared_ptr<NativeApiStructObjectHostObject> getNativeStructHostObject(
    Runtime& runtime, const Object& object) {
#ifdef TARGET_ENGINE_HERMES
  if (!object.hasNativeState<NativeApiStructObjectState>(runtime)) {
    return nullptr;
  }
#endif
  auto state = object.getNativeState<NativeApiStructObjectState>(runtime);
  return state != nullptr ? state->host() : nullptr;
}

#if defined(TARGET_ENGINE_JSC) || defined(TARGET_ENGINE_HERMES)
// Accessors shared by every instance of a struct type. Fields are enumerable,
// so spread, Object.assign and Object.keys copy them.
Object makeNativeStructDescriptors(
    Runtime& runtime,
    const std::shared_ptr<NativeApiStructObjectHostObject>& host) {
  Object descriptors(runtime);
  const auto info = host->info();
  auto names = host->getPropertyNames(runtime);
  for (const char* name : {"kind", "name", "sizeof", "address", "toString"}) {
    names.push_back(PropNameID::forAscii(runtime, name));
  }
  for (const auto& propertyName : names) {
    std::string property = propertyName.utf8(runtime);
    const bool isField = info != nullptr && std::any_of(
        info->fields.begin(), info->fields.end(),
        [&](const NativeApiAggregateField& field) {
          return field.name == property;
        });

    Object descriptor(runtime);
    descriptor.setProperty(runtime, "enumerable", isField);
    descriptor.setProperty(
        runtime, "get",
        Function::createFromHostFunction(
            runtime, PropNameID::forAscii(runtime, property), 0,
            [property](Runtime& runtime, const Value& receiver, const Value*,
                       size_t) -> Value {
              auto host = receiver.isObject()
                  ? getNativeStructHostObject(runtime, receiver.asObject(runtime))
                  : nullptr;
              if (host == nullptr) {
                throw JSError(runtime, "Invalid struct receiver");
              }
              return host->get(runtime,
                               PropNameID::forAscii(runtime, property));
            }));
    if (isField) {
      descriptor.setProperty(
          runtime, "set",
          Function::createFromHostFunction(
              runtime, PropNameID::forAscii(runtime, property), 1,
              [property](Runtime& runtime, const Value& receiver,
                         const Value* args, size_t count) -> Value {
                auto host = receiver.isObject() && count > 0
                    ? getNativeStructHostObject(runtime,
                                                receiver.asObject(runtime))
                    : nullptr;
                if (host == nullptr) {
                  throw JSError(runtime, "Invalid struct receiver");
                }
                host->set(runtime, PropNameID::forAscii(runtime, property),
                          args[0]);
                return Value::undefined();
              }));
    }
    descriptors.setProperty(runtime, property.c_str(), descriptor);
  }
  return descriptors;
}
#endif

#else
std::shared_ptr<NativeApiStructObjectHostObject> getNativeStructHostObject(
    Runtime& runtime, const Object& object) {
  return object.isHostObject<NativeApiStructObjectHostObject>(runtime)
      ? object.getHostObject<NativeApiStructObjectHostObject>(runtime)
      : nullptr;
}
#endif

Object createNativeStructHostObject(
    Runtime& runtime, std::shared_ptr<NativeApiStructObjectHostObject> host) {
#if defined(TARGET_ENGINE_JSC) || defined(TARGET_ENGINE_HERMES)
  auto bridge = host->bridge();
  bridge->requireOwnerRuntime(runtime);
  Object object(runtime);
  object.setNativeState(runtime,
                        std::make_shared<NativeApiStructObjectState>(host));
  // The accessors depend only on the field names. The info can't be the key:
  // types without metadata get a temporary one.
  std::string fieldNames;
  if (const auto info = host->info()) {
    for (const auto& field : info->fields) {
      fieldNames.append(field.name).push_back(' ');
    }
  }
  Value descriptors = bridge->findStructDescriptors(runtime, fieldNames);
  if (descriptors.isUndefined()) {
    descriptors = Value(runtime, makeNativeStructDescriptors(runtime, host));
    bridge->rememberStructDescriptors(runtime, fieldNames, descriptors);
  }
  Function defineProperties =
      runtime.global()
          .getPropertyAsObject(runtime, "Object")
          .getPropertyAsFunction(runtime, "defineProperties");
  defineProperties.call(runtime, object, descriptors);
  return object;
#else
  return Object::createFromHostObject(runtime, host);
#endif
}
