#include <cassert>

#include "IR.h"
#include "clang-c/Index.h"

namespace metagen {

MemberDecl::MemberDecl(CXCursor cursor,
                       std::vector<std::string>* classTypeParameters) {
  optional = clang_Cursor_isObjCOptional(cursor);

  if (gCaptureAvailability) {
    availability = getAvailabilityInfo(cursor);
  }

  CXCursorKind cursorKind = clang_getCursorKind(cursor);

  switch (cursorKind) {
    case CXCursor_ObjCClassMethodDecl:
    case CXCursor_ObjCInstanceMethodDecl: {
      kind = kMemberMethod;
      isStatic = cursorKind == CXCursor_ObjCClassMethodDecl;

      CXString cxname = clang_getCursorSpelling(cursor);
      methodSelector = clang_getCString(cxname);
      name = jsifySelector(methodSelector);
      clang_disposeString(cxname);

      returnOwned = cursorHasReturnsRetainedAttribute(cursor);

      auto argc = clang_Cursor_getNumArguments(cursor);
      if (argc > 0) {
        parameters.reserve(static_cast<size_t>(argc));
      }

      for (int i = 0; i < argc; i++) {
        ParameterDecl param;
        auto arg = clang_Cursor_getArgument(cursor, i);
        auto argName = clang_getCursorSpelling(arg);
        param.name = jsifyName(clang_getCString(argName));
        clang_disposeString(argName);
        auto argType = clang_getCursorType(arg);
        param.type = TypeSpec(argType, classTypeParameters);
        auto cxTypeString = clang_getCursorPrettyPrinted(arg, 0);
        std::string prettyPrint = clang_getCString(cxTypeString);
        clang_disposeString(cxTypeString);
        if (prettyPrint.find("Nullable") != std::string::npos) {
          param.type.isNullable = true;
        }
        parameters.emplace_back(std::move(param));
      }

      isVariadic = clang_Cursor_isVariadic(cursor);

      returnType =
          TypeSpec(clang_getCursorResultType(cursor), classTypeParameters);

      const bool returnsObject = returnType.kind == kTypeObject ||
                                 returnType.kind == kTypeInstanceObject ||
                                 returnType.kind == kTypeAnyObject;
      isInit = returnsObject && !isStatic &&
               isInMethodFamily(methodSelector, "init");
      if (isInit ||
          (returnsObject && isStatic &&
           (isInMethodFamily(methodSelector, "alloc") || name == "new"))) {
        returnType = TypeSpec();
        returnType.kind = kTypeInstanceObject;
        return;
      }

      auto cxTypeString = clang_getCursorPrettyPrinted(cursor, 0);
      std::string typeString = clang_getCString(cxTypeString);
      clang_disposeString(cxTypeString);
      typeString = typeString.substr(0, typeString.find(")"));
      if (typeString.find("Nullable") != std::string::npos) {
        returnType.isNullable = true;
      }

      break;
    }

    case CXCursor_ObjCPropertyDecl: {
      kind = kMemberProperty;

      CXString cxname = clang_Cursor_getObjCPropertyGetterName(cursor);
      getterSelector = clang_getCString(cxname);
      CXString cxPropertyName = clang_getCursorSpelling(cursor);
      std::string propertyName = clang_getCString(cxPropertyName);
      name = jsifyName(propertyName);
      clang_disposeString(cxname);
      clang_disposeString(cxPropertyName);

      cxname = clang_Cursor_getObjCPropertySetterName(cursor);
      setterSelector = clang_getCString(cxname);
      setterName = jsifySelector(setterSelector);
      clang_disposeString(cxname);

      auto attrKind = clang_Cursor_getObjCPropertyAttributes(cursor, 0);
      isReadonly = (attrKind & CXObjCPropertyAttr_readonly) != 0;
      isStatic = (attrKind & CXObjCPropertyAttr_class) != 0;

      CXType cxtype = clang_getCursorType(cursor);
      propertyType = TypeSpec(cxtype, classTypeParameters);

      CXString cxTypeString = clang_getCursorPrettyPrinted(cursor, 0);
      std::string typeString = clang_getCString(cxTypeString);
      clang_disposeString(cxTypeString);

      if (typeString.find("Nullable") != std::string::npos) {
        propertyType.isNullable = true;
      }
      break;
    }

    default:
      assert(false && "invalid member kind");
      break;
  }
}

}  // namespace metagen
