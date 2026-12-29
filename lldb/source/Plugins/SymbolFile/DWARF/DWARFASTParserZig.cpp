//===-- DWARFASTParserZig.cpp ---------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "DWARFASTParserZig.h"

#include "DWARFAttribute.h"
#include "DWARFDIE.h"
#include "DWARFDeclContext.h"
#include "DWARFUnit.h"
#include "SymbolFileDWARF.h"
#include "SymbolFileDWARFDebugMap.h"

#include "Plugins/TypeSystem/Zig/TypeSystemZig.h"
#include "Plugins/TypeSystem/Zig/VariableZig.h"
#include "Plugins/TypeSystem/Zig/ZigValue.h"
#include "lldb/Symbol/CompileUnit.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Target/Language.h"
#include "lldb/Utility/Endian.h"

#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/StringExtras.h"
#include "llvm/ADT/StringSwitch.h"
#include "llvm/Support/FormatAdapters.h"

#include <utility>

using namespace lldb;
using namespace lldb_private;
using namespace lldb_private::plugin::dwarf;
using namespace llvm::dwarf;

namespace {
/// Parsed form of all attributes that are relevant for type reconstruction.
/// Some attributes are relevant for all kinds of types (declaration), while
/// others are only meaningful to a specific type (is_virtual)
struct TypeAttributes {
  explicit TypeAttributes(const DWARFDIE &die);

  ConstString ContainerName(llvm::StringRef kind) const;

  bool is_artificial = false;
  llvm::StringRef name;
  bool is_declaration = false;
  Declaration decl;
  DWARFDIE abstract_origin;
  DWARFDIE signature;
  DWARFDIE type;
  std::optional<ZigPointerType::Size> pointer_size;
  DWARFFormValue sentinel;
  bool is_allowzero = false;
  std::optional<uint64_t> bit_size;
  std::optional<uint64_t> byte_size;
  llvm::MaybeAlign align;
  uint8_t encoding = 0;
  bool is_vector = false;
  uint8_t address_class = 0;
};

/// Parsed form of all attributes that are relevant for parsing type members.
struct MemberAttributes {
  explicit MemberAttributes(const DWARFDIE &die);

  bool is_artificial = false;
  bool is_comptime = false;
  llvm::StringRef name;
  DWARFDIE type;
  llvm::MaybeAlign align;
  DWARFFormValue default_value;
  DWARFDIE comptime_value;
  uint64_t bit_offset = 0;
};
} // namespace

char DWARFASTParserZig::ID;

DWARFASTParserZig::DWARFASTParserZig(TypeSystemZig &ast) : m_ast(ast) {
  m_parent_to_children_indices.push_back(m_parent_to_children.size());
}

DWARFASTParserZig::~DWARFASTParserZig() = default;

std::unique_ptr<DWARFASTParser>
DWARFASTParserZig::CreateInstance(TypeSystem &type_system) {
  if (auto *ast = llvm::dyn_cast<TypeSystemZig>(&type_system))
    return std::make_unique<DWARFASTParserZig>(*ast);
  return nullptr;
}

TypeSP DWARFASTParserZig::ParseTypeFromDWARF(const SymbolContext &sc,
                                             const DWARFDIE &die,
                                             bool *type_is_new_ptr) {
  if (type_is_new_ptr)
    *type_is_new_ptr = false;

  if (!die)
    return nullptr;

  // Set a bit that lets us know that we are currently parsing this
  SymbolFileDWARF *dwarf = die.GetDWARF();
  if (auto [it, inserted] =
          dwarf->GetDIEToType().try_emplace(die.GetDIE(), DIE_IS_BEING_PARSED);
      !inserted) {
    if (it->getSecond() == nullptr || it->getSecond() == DIE_IS_BEING_PARSED)
      return nullptr;
    return it->getSecond()->shared_from_this();
  }

  const TypeAttributes attrs(die);

  TypeSP type_sp;
  if (DWARFDIE signature = attrs.signature) {
    type_sp = ParseTypeFromDWARF(sc, signature, type_is_new_ptr);
  } else {
    if (type_is_new_ptr)
      *type_is_new_ptr = true;

    ModuleSP module_sp = dwarf->GetObjectFile()->GetModule();
    lldb::user_id_t encoding_uid = LLDB_INVALID_UID;
    Type::EncodingDataType encoding_uid_type = Type::eEncodingIsUID;
    CompilerType zig_type;
    ZigScope *zig_scope = nullptr;
    bool is_forward = false;
    const dw_tag_t tag = die.Tag();
    switch (tag) {
    default:
      break;
    case DW_TAG_typedef:
    case DW_TAG_const_type:
    case DW_TAG_volatile_type: {
      if (Type *type = attrs.type.ResolveType()) {
        encoding_uid = attrs.type.GetID();
        switch (tag) {
        default:
          llvm_unreachable("already checked");
        case DW_TAG_typedef:
          encoding_uid_type = Type::eEncodingIsTypedefUID;
          break;
        case DW_TAG_const_type:
          encoding_uid_type = Type::eEncodingIsConstUID;
          break;
        case DW_TAG_volatile_type:
          encoding_uid_type = Type::eEncodingIsVolatileUID;
          break;
        }
        zig_type = type->GetForwardCompilerType();
      }
      break;
    }
    case DW_TAG_unspecified_type:
      if (attrs.name == "type")
        zig_type = m_ast.GetTypeType();
      else if (attrs.name == "void")
        zig_type = m_ast.GetVoidType();
      else if (attrs.name == "noreturn")
        zig_type = m_ast.GetNoReturnType();
      else if (attrs.name == "comptime_float")
        zig_type = m_ast.GetComptimeFloatType();
      else if (attrs.name == "comptime_int")
        zig_type = m_ast.GetComptimeIntType();
      else if (attrs.name == "@TypeOf(undefined)")
        zig_type = m_ast.GetUndefinedType();
      else if (attrs.name == "@TypeOf(null)")
        zig_type = m_ast.GetNullType();
      else if (attrs.name == "anyopaque")
        zig_type = m_ast.GetAnyOpaqueType();
      else if (attrs.name == "@EnumLiteral()")
        zig_type = m_ast.GetEnumLiteralType();
      else if (attrs.name == "anytype")
        zig_type = m_ast.GetAnyType();
      break;
    case DW_TAG_base_type:
      switch (attrs.encoding) {
      default:
        module_sp->ReportError(
            "[{0:x16}]: unhandled encoding {1:x2}, please file a bug and "
            "attach the file at the start of this error message",
            die.GetOffset(), attrs.encoding);
        return nullptr;
      case DW_ATE_boolean:
        zig_type = m_ast.GetBoolType();
        break;
      case DW_ATE_signed:
      case DW_ATE_unsigned:
        zig_type = m_ast.GetIntType(attrs.name, attrs.encoding == DW_ATE_signed,
                                    attrs.bit_size.value_or(0),
                                    attrs.byte_size.value_or(0), attrs.align);
        break;
      case DW_ATE_float:
        zig_type = m_ast.GetFloatType(attrs.name, attrs.bit_size.value_or(0),
                                      attrs.byte_size.value_or(0), attrs.align);
        break;
      }
      break;
    case DW_TAG_pointer_type: {
      if (Type *child_type = attrs.type.ResolveType()) {
        ZigType *zig_child_type =
            m_ast.UnwrapType(child_type->GetForwardCompilerType());
        uint32_t encoding_mask = child_type->GetEncodingMask();
        ZigValue *sentinel = nullptr;
        if (attrs.pointer_size) {
          llvm::MaybeAlign align;
          if (encoding_mask >> Type::eEncodingIsTypedefUID & 1u)
            align = TypeAttributes(dwarf->GetDIE(child_type->GetID())).align;
          switch (*attrs.pointer_size) {
          case ZigPointerType::Size::Many:
            if (attrs.sentinel.IsValid() &&
                !(sentinel = ParseValue(attrs.sentinel, zig_child_type)))
              break;
            [[fallthrough]];
          case ZigPointerType::Size::One:
          case ZigPointerType::Size::C:
            zig_type = m_ast.GetPointerType(
                *attrs.pointer_size, sentinel, attrs.is_allowzero, align,
                ZigPointerType::AddressSpace(attrs.address_class),
                encoding_mask >> Type::eEncodingIsConstUID & 1u,
                encoding_mask >> Type::eEncodingIsVolatileUID & 1u,
                zig_child_type);
            break;
          case ZigPointerType::Size::Slice:
            break;
          }
        } else {
          ZigPointerType::Size size;
          llvm::StringRef name = attrs.name;
          if (name.consume_front("[*")) {
            if (name.consume_front("c")) {
              size = ZigPointerType::Size::C;
              if (attrs.sentinel.IsValid())
                break;
            } else {
              size = ZigPointerType::Size::Many;
              bool has_sentinel = name.consume_front(":");
              if (has_sentinel != attrs.sentinel.IsValid())
                break;
              if (has_sentinel) {
                name = name.substr(name.find(']'));
                if (!(sentinel = ParseValue(attrs.sentinel, zig_child_type)))
                  break;
              }
            }
            if (!name.consume_front("]"))
              break;
          } else if (name.consume_front("*")) {
            size = ZigPointerType::Size::One;
            if (attrs.sentinel.IsValid())
              break;
          } else
            break;
          bool is_allowzero = size == ZigPointerType::Size::C ||
                              name.consume_front("allowzero ");
          if (name.consume_front("align("))
            name = name.substr(name.find(") ")).substr(2);
          if (name.consume_front("addrspace("))
            name = name.substr(name.find(") ")).substr(2);
          bool is_const = name.consume_front("const ");
          if (is_const != (encoding_mask >> Type::eEncodingIsConstUID & 1u))
            break;
          bool is_volatile = name.consume_front("volatile ");
          if (is_volatile !=
              (encoding_mask >> Type::eEncodingIsVolatileUID & 1u))
            break;
          zig_type = m_ast.GetPointerType(
              size, sentinel, is_allowzero, attrs.align,
              ZigPointerType::AddressSpace(attrs.address_class), is_const,
              is_volatile, zig_child_type);
        }
      }
      break;
    }
    case DW_TAG_array_type: {
      Type *child_type = attrs.type.ResolveType();
      DWARFDIE subrange = die.GetFirstChild();
      if (child_type && subrange.Tag() == DW_TAG_subrange_type) {
        ZigType *zig_child_type =
            m_ast.UnwrapType(child_type->GetForwardCompilerType());
        uint64_t len = subrange.GetAttributeValueAsUnsigned(DW_AT_count, 0);
        if (attrs.is_vector)
          zig_type = m_ast.GetVectorType(len, zig_child_type);
        else {
          ZigValue *sentinel = ParseValue(attrs.sentinel, zig_child_type);
          if ((sentinel != nullptr) != attrs.sentinel.IsValid())
            break;
          zig_type = m_ast.GetArrayType(len, sentinel, zig_child_type);
        }
      }
      break;
    }
    case DW_TAG_enumeration_type: {
      ZigType *zig_backing_type;
      if (Type *backing_type = attrs.type.ResolveType())
        zig_backing_type =
            m_ast.UnwrapType(backing_type->GetForwardCompilerType());
      else
        zig_backing_type = m_ast.UnwrapType(m_ast.GetNoReturnType());
      llvm::SmallVector<ZigTagField, 16> fields;
      if (ZigIntegralType *zig_backing_integral_type =
              llvm::dyn_cast_if_present<ZigIntType>(zig_backing_type)) {
        bool is_signed = zig_backing_integral_type->IsSigned();
        uint16_t bit_size = zig_backing_integral_type->GetBitSize();
        for (DWARFDIE child_die : die.children()) {
          if (child_die.Tag() != DW_TAG_enumerator)
            continue;
          if (std::optional<uint64_t> value =
                  child_die.GetAttributeValueAsOptionalUnsigned(
                      DW_AT_const_value))
            fields.emplace_back(
                ConstString(child_die.GetName()),
                m_ast.GetIntegralValue(
                    zig_backing_integral_type,
                    llvm::APSInt(llvm::APInt(bit_size, *value, is_signed),
                                 !is_signed)));
        }
      } else if (!llvm::isa<ZigNoReturnType>(zig_backing_type))
        break;
      if ((attrs.is_artificial &&
           die.GetParent().Tag() == DW_TAG_compile_unit) ||
          attrs.name == "anyerror" ||
          (attrs.name.starts_with("error{") && attrs.name.ends_with('}')))
        zig_type = m_ast.GetErrorSetType(attrs.name, zig_backing_type, fields);
      else if ((attrs.is_artificial &&
                die.GetParent().Tag() == DW_TAG_union_type) ||
               (attrs.name.starts_with("@typeInfo(") &&
                attrs.name.ends_with(").@\"union\".tag_type.?")))
        zig_type = m_ast.GetGeneratedTagType(zig_backing_type, fields);
      else
        zig_type = m_ast.GetEnumType(attrs.ContainerName("enum"),
                                     zig_backing_type, fields);
      is_forward = true;
      break;
    }
    case DW_TAG_structure_type:
      if (DWARFDIE first_member_die = die.GetFirstChild();
          first_member_die.Tag() == DW_TAG_member) {
        const MemberAttributes first_member_attrs(first_member_die);
        if (first_member_attrs.is_artificial) {
          if (first_member_attrs.name == "ptr") {
            if (Type *many_ptr_type = first_member_attrs.type.ResolveType())
              if (ZigPointerType *zig_many_ptr_type =
                      llvm::dyn_cast<ZigPointerType>(m_ast.UnwrapType(
                          many_ptr_type->GetForwardCompilerType())))
                if (zig_many_ptr_type->GetSize() == ZigPointerType::Size::Many)
                  zig_type =
                      m_ast.GetPointerType(ZigPointerType::Size::Slice,
                                           zig_many_ptr_type->GetSentinel(),
                                           zig_many_ptr_type->IsAllowZero(),
                                           zig_many_ptr_type->GetPointerAlign(),
                                           zig_many_ptr_type->GetAddressSpace(),
                                           zig_many_ptr_type->IsConst(),
                                           zig_many_ptr_type->IsVolatile(),
                                           zig_many_ptr_type->GetChildType());
          }
          if (zig_type) {
            for (DWARFDIE member_die : die.children()) {
              if (member_die.Tag() != DW_TAG_member)
                continue;
              const MemberAttributes member_attrs(member_die);
              if (Type *member_type = member_attrs.type.ResolveType())
                member_type->GetLayoutCompilerType().GetCompleteType();
            }
            break;
          }
        }
      }
      if (Type *backing_type = attrs.type.ResolveType()) {
        zig_type = m_ast.GetPackedStructType(
            attrs.ContainerName("packed struct"),
            backing_type->GetForwardCompilerType().GetOpaqueQualType());
        is_forward = true;
      } else if (attrs.is_artificial or attrs.name.starts_with("struct {")) {
        llvm::SmallVector<ZigTupleField, 8> fields;
        uint32_t byte_offset = 0;
        for (DWARFDIE member_die : die.children()) {
          if (member_die.Tag() != DW_TAG_member)
            continue;
          const MemberAttributes member_attrs(member_die);
          Type *member_type = member_attrs.type.ResolveType();
          if (!member_type) {
            if (!member_attrs.name.empty())
              module_sp->ReportError(
                  "{0:x8}: DW_TAG_member '{1}' refers to type {2:x16} which "
                  "was unable to be parsed",
                  uint32_t(die.GetID()), member_attrs.name,
                  member_attrs.type.GetOffset());
            else
              module_sp->ReportError("{0:x8}: DW_TAG_member refers to type "
                                     "{1:x16} which was unable to be parsed",
                                     uint32_t(die.GetID()),
                                     member_attrs.type.GetOffset());
            return nullptr;
          }
          CompilerType member_compiler_type =
              member_type->GetLayoutCompilerType();
          member_compiler_type.GetCompleteType();
          ZigType *member_zig_type = m_ast.UnwrapType(member_compiler_type);
          llvm::Align member_zig_align = member_zig_type->GetAlign();
          if (member_attrs.align && *member_attrs.align != member_zig_align)
            return nullptr;
          if (!member_attrs.is_comptime) {
            byte_offset = alignTo(byte_offset, member_zig_align);
            if (!member_attrs.is_comptime &&
                member_attrs.bit_offset != byte_offset * 8)
              return nullptr;
          }
          ZigValue *member_zig_default_value;
          if (!member_attrs.is_comptime)
            member_zig_default_value = nullptr;
          else if (member_attrs.comptime_value)
            member_zig_default_value =
                ParseComptimeValue(member_attrs.comptime_value);
          else if (member_attrs.default_value.IsValid())
            member_zig_default_value =
                ParseValue(member_attrs.default_value, member_zig_type);
          else
            member_zig_default_value =
                m_ast.GetOnlyPossibleValue(member_zig_type);
          if ((member_zig_default_value != nullptr) != member_attrs.is_comptime)
            return nullptr;
          fields.emplace_back(member_zig_type, member_zig_default_value);
          if (!member_attrs.is_comptime)
            byte_offset += member_zig_type->GetByteSize();
        }
        zig_type = m_ast.GetTupleType(fields, attrs.byte_size.value_or(0),
                                      attrs.align.valueOrOne());
      } else {
        zig_type = m_ast.GetStructType(attrs.ContainerName("struct"),
                                       attrs.byte_size.value_or(0),
                                       attrs.align.valueOrOne());
        is_forward = true;
      }
      break;
    case DW_TAG_union_type:
      if (DWARFDIE part_die = die.GetFirstChild();
          part_die.Tag() == DW_TAG_variant_part) {
        if (DWARFDIE discr_die = part_die.GetReferencedDIE(DW_AT_discr);
            discr_die.Tag() == DW_TAG_member) {
          const MemberAttributes discr_attrs(discr_die);
          if (!discr_attrs.is_artificial)
            break;
          if (discr_attrs.name == "tag") {
            if (Type *tag_type = discr_attrs.type.ResolveType()) {
              zig_type = m_ast.GetTaggedUnionType(
                  attrs.ContainerName("union"),
                  tag_type->GetLayoutCompilerType().GetOpaqueQualType(),
                  discr_attrs.bit_offset / 8, attrs.byte_size.value_or(0),
                  attrs.align.valueOrOne());
              is_forward = true;
            }
          } else {
            CompilerType opt_child_type, error_type, value_type;
            for (DWARFDIE discr_child_die : part_die.children()) {
              switch (discr_child_die.Tag()) {
              default:
                break;
              case DW_TAG_member:
                if (Type *member_type = GetTypeForDIE(discr_child_die))
                  member_type->GetLayoutCompilerType().GetCompleteType();
                break;
              case DW_TAG_variant:
                for (DWARFDIE variant_child_die : discr_child_die.children()) {
                  if (variant_child_die.Tag() != DW_TAG_member)
                    continue;
                  const MemberAttributes member_attrs(variant_child_die);
                  Type *member_type = member_attrs.type.ResolveType();
                  if (!member_type)
                    continue;
                  CompilerType member_zig_type =
                      member_type->GetLayoutCompilerType();
                  member_zig_type.GetCompleteType();
                  if (zig_type)
                    continue;
                  std::optional<uint64_t> discr_value =
                      discr_child_die.GetAttributeValueAsOptionalUnsigned(
                          DW_AT_discr_value);
                  if (discr_attrs.name == "has_value" &&
                      member_attrs.name == "?" && discr_value == std::nullopt)
                    opt_child_type = member_zig_type;
                  else if (discr_attrs.name == "is_error" &&
                           member_attrs.name == "error" &&
                           discr_value == std::nullopt)
                    error_type = member_zig_type;
                  else if (discr_attrs.name == "is_error" &&
                           member_attrs.name == "value" && discr_value == 0)
                    value_type = member_zig_type;
                }
                break;
              }
              if (discr_attrs.name == "has_value" && opt_child_type)
                zig_type =
                    m_ast.GetOptionalType(opt_child_type.GetOpaqueQualType());
              else if (discr_attrs.name == "is_error" && value_type &&
                       error_type)
                zig_type =
                    m_ast.GetErrorUnionType(error_type.GetOpaqueQualType(),
                                            value_type.GetOpaqueQualType());
            }
          }
        }
      } else if (Type *backing_type = attrs.type.ResolveType()) {
        zig_type = m_ast.GetPackedUnionType(
            attrs.ContainerName("packed union"),
            backing_type->GetForwardCompilerType().GetOpaqueQualType());
        is_forward = true;
      } else {
        zig_type = m_ast.GetUnionType(attrs.ContainerName("union"),
                                      attrs.byte_size.value_or(0),
                                      attrs.align.valueOrOne());
        is_forward = true;
      }
      break;
    case DW_TAG_inlined_subroutine:
    case DW_TAG_subprogram:
    case DW_TAG_subroutine_type: {
      CompilerType zig_ret_type;
      if (Type *ret_type = attrs.type.ResolveType())
        zig_ret_type = ret_type->GetForwardCompilerType();
      else
        zig_ret_type = m_ast.GetVoidType();

      llvm::SmallVector<ZigType *, 16> param_types;
      bool is_var_args = false;
      bool has_generic_params = false;
      ParseChildParameters(die, true, is_var_args, has_generic_params,
                           param_types);

      zig_type = m_ast.GetFunctionType(param_types, is_var_args,
                                       zig_ret_type.GetOpaqueQualType());
      if (!attrs.name.empty() && tag == DW_TAG_subprogram)
        if (CompilerDeclContext parent =
                GetDeclContextContainingUIDFromDWARF(die))
          zig_scope = m_ast.GetFunction(parent.GetOpaqueDeclContext(),
                                        ConstString(attrs.name),
                                        zig_type.GetOpaqueQualType());
      break;
    }
    }
    if (!zig_type) {
      module_sp->ReportError(
          "[{0:x16}]: unhandled type DIE with tag {1:x4} ({2}), please file a "
          "bug and attach the file at the start of this error message",
          die.GetOffset(), uint16_t(tag), DW_TAG_value_to_name(tag));
      return nullptr;
    }
    type_sp = dwarf->MakeType(die.GetID(), attrs.name.str(), attrs.byte_size,
                              nullptr, encoding_uid, encoding_uid_type,
                              &attrs.decl, zig_type, Type::ResolveState::Full);
    UpdateSymbolContextScopeForType(sc, die, type_sp);

    if (is_forward && type_sp) {
      // Leave this as a forward declaration until we need to know
      // the details of the type. lldb_private::Type will
      // automatically call the SymbolFile virtual function
      // "SymbolFileDWARF::CompleteType(Type *)" When the definition
      // needs to be defined.
      bool inserted =
          dwarf->GetForwardDeclCompilerTypeToDIE()
              .try_emplace(zig_type.GetOpaqueQualType(), *die.GetDIERef())
              .second;
      (void)inserted;
      assert(inserted && "Type already in the forward declaration map!");

      assert(!zig_scope && "forward scopes are handled here");
      zig_scope =
          m_ast.UnwrapScope(m_ast.GetCompilerDeclContextForType(zig_type));
    }
    LinkScopeToDIE(zig_scope, die);
  }
  if (type_sp)
    dwarf->GetDIEToType()[die.GetDIE()] = type_sp.get();
  return type_sp;
}

ConstString
DWARFASTParserZig::ConstructDemangledNameFromDWARF(const DWARFDIE &die) {
  llvm_unreachable("unimplemented");
}

VariableSP
DWARFASTParserZig::ParseVariableFromDWARF(const SymbolContext &sc,
                                          const DWARFDIE &die,
                                          const lldb::addr_t func_low_pc) {
  const dw_tag_t tag = die.Tag();

  if (tag != DW_TAG_variable && tag != DW_TAG_constant &&
      tag != DW_TAG_member && (tag != DW_TAG_formal_parameter || !sc.function))
    return nullptr;

  DWARFAttributes attributes = die.GetAttributes();
  const char *name = nullptr;
  const char *mangled = nullptr;
  Declaration decl;
  DWARFFormValue type_die_form;
  bool is_external = false;
  bool is_artificial = false;
  DWARFFormValue const_value_form, location_form;
  Variable::RangeList scope_ranges;

  for (size_t i = 0; i < attributes.Size(); ++i)
    if (DWARFFormValue form_value;
        attributes.ExtractFormValueAtIndex(i, form_value))
      switch (attributes.AttributeAtIndex(i)) {
      default:
        break;
      case DW_AT_decl_file:
        decl.SetFile(
            attributes.CompileUnitAtIndex(i)->GetFile(form_value.Unsigned()));
        break;
      case DW_AT_decl_line:
        decl.SetLine(form_value.Unsigned());
        break;
      case DW_AT_decl_column:
        decl.SetColumn(form_value.Unsigned());
        break;
      case DW_AT_name:
        name = form_value.AsCString();
        break;
      case DW_AT_linkage_name:
        mangled = form_value.AsCString();
        break;
      case DW_AT_type:
        type_die_form = form_value;
        break;
      case DW_AT_external:
        is_external = form_value.Boolean();
        break;
      case DW_AT_const_value:
        const_value_form = form_value;
        break;
      case DW_AT_location:
        location_form = form_value;
        break;
      case DW_AT_artificial:
        is_artificial = form_value.Boolean();
        break;
      }

  // Prefer DW_AT_location over DW_AT_const_value. Both can be emitted e.g.
  // for static constexpr member variables -- DW_AT_const_value and
  // DW_AT_location will both be present in the DIE defining the member.
  bool location_is_const_value_data =
      const_value_form.IsValid() && !location_form.IsValid();

  SymbolFileDWARF *dwarf = die.GetDWARF();
  ModuleSP module_sp = dwarf->GetObjectFile()->GetModule();

  DWARFExpressionList location_list = [&] {
    if (location_form.IsValid())
      return SymbolFileDWARF::GetExprListFromAtLocation(
          location_form, module_sp, die, func_low_pc);
    if (const_value_form.IsValid())
      return SymbolFileDWARF::GetExprListFromAtConstValue(const_value_form,
                                                          module_sp, die);
    return DWARFExpressionList(module_sp, DWARFExpression(), die.GetCU());
  }();

  bool is_static_member;
  switch (die.GetParent().Tag()) {
  default:
    is_static_member = false;
    break;
  case DW_TAG_enumeration_type:
  case DW_TAG_structure_type:
  case DW_TAG_union_type:
    is_static_member = true;
    break;
  }

  ValueType scope = eValueTypeInvalid;

  if (tag == DW_TAG_formal_parameter)
    scope = eValueTypeVariableArgument;
  else {
    bool is_static_lifetime =
        location_form.IsValid() && !location_list.IsValid();
    // Check if the location has a DW_OP_addr with any address value...
    lldb::addr_t location_DW_OP_addr = LLDB_INVALID_ADDRESS;
    if (!location_is_const_value_data) {
      if (const DWARFExpression *location =
              location_list.GetAlwaysValidExpr()) {
        if (auto maybe_location_DW_OP_addr =
                location->GetLocation_DW_OP_addr(location_form.GetUnit())) {
          location_DW_OP_addr = *maybe_location_DW_OP_addr;
        } else {
          StreamString strm;
          location->DumpLocation(&strm, eDescriptionLevelFull, nullptr);
          dwarf->GetObjectFile()->GetModule()->ReportError(
              "{0:x16}: {1} ({2}) has an invalid location: {3}: {4}",
              die.GetOffset(), DW_TAG_value_to_name(die.Tag()), die.Tag(),
              llvm::fmt_consume(maybe_location_DW_OP_addr.takeError()),
              strm.GetData());
        }
      }
      if (location_DW_OP_addr != LLDB_INVALID_ADDRESS)
        is_static_lifetime = true;
    }
    SymbolFileDWARFDebugMap *debug_map_symfile = dwarf->GetDebugMapSymfile();
    if (debug_map_symfile)
      // Set the module of the expression to the linked module
      // instead of the object file so the relocated address can be
      // found there.
      location_list.SetModule(debug_map_symfile->GetObjectFile()->GetModule());

    if (is_static_lifetime) {
      if (is_external)
        scope = eValueTypeVariableGlobal;
      else
        scope = eValueTypeVariableStatic;

      if (debug_map_symfile) {
        // The DW_OP_addr is not zero, but it contains a .o file address
        // which needs to be linked up correctly.
        const lldb::addr_t exe_file_addr =
            debug_map_symfile->LinkOSOFileAddress(dwarf, location_DW_OP_addr);
        if (exe_file_addr != LLDB_INVALID_ADDRESS) {
          // Update the file address for this variable
          DWARFExpression *location =
              location_list.GetMutableExpressionAtAddress();
          location->Update_DW_OP_addr(die.GetCU(), exe_file_addr);
        } else {
          // Variable didn't make it into the final executable
          return nullptr;
        }
      }
    } else {
      if (location_is_const_value_data && die.IsGlobalOrStaticScopeVariable())
        scope = eValueTypeVariableStatic;
      else {
        scope = eValueTypeVariableLocal;
        if (debug_map_symfile) {
          // We need to check for TLS addresses that we need to fixup
          if (location_list.ContainsThreadLocalStorage()) {
            location_list.LinkThreadLocalStorage(
                debug_map_symfile->GetObjectFile()->GetModule(),
                [dwarf, debug_map_symfile](
                    lldb::addr_t unlinked_file_addr) -> lldb::addr_t {
                  return debug_map_symfile->LinkOSOFileAddress(
                      dwarf, unlinked_file_addr);
                });
            scope = eValueTypeVariableThreadLocal;
          }
        }
      }
    }
  }

  SymbolContextScope *symbol_context_scope = nullptr;
  const DWARFDIE sc_parent_die = dwarf->GetParentSymbolContextDIE(die);
  switch (sc_parent_die.Tag()) {
  default:
    symbol_context_scope = sc.comp_unit;
    break;
  case DW_TAG_inlined_subroutine:
  case DW_TAG_subprogram:
  case DW_TAG_lexical_block:
    if (sc.function) {
      symbol_context_scope =
          sc.function->GetBlock(true).FindBlockByID(sc_parent_die.GetID());
      if (symbol_context_scope == nullptr)
        symbol_context_scope = sc.function;
    }
    break;
  }
  if (!symbol_context_scope) {
    // Not ready to parse this variable yet. It might be a global or static
    // variable that is in a function scope and the function in the symbol
    // context wasn't filled in yet
    return nullptr;
  }

  auto type_sp = std::make_shared<SymbolFileType>(
      *dwarf, type_die_form.Reference().GetID());
  return std::make_shared<VariableZig>(
      die.GetID(), llvm::StringRef(name).str(), mangled, type_sp, scope,
      symbol_context_scope, scope_ranges, &decl, location_list, is_external,
      is_artificial, location_is_const_value_data, is_static_member);
}

Function *DWARFASTParserZig::ParseFunctionFromDWARF(CompileUnit &comp_unit,
                                                    const DWARFDIE &die,
                                                    AddressRanges func_ranges) {
  llvm::DWARFAddressRangesVector unused_func_ranges;
  const char *name = nullptr;
  const char *mangled = nullptr;
  std::optional<std::pair<DWARFUnit *, size_t>> decl_file;
  std::optional<int> decl_line;
  std::optional<int> decl_column;
  std::optional<std::pair<DWARFUnit *, size_t>> call_file;
  std::optional<int> call_line;
  std::optional<int> call_column;
  DWARFExpressionList frame_base;

  const dw_tag_t tag = die.Tag();

  if (tag != DW_TAG_subprogram)
    return nullptr;

  if (die.GetDIENamesAndRanges(name, mangled, unused_func_ranges, decl_file,
                               decl_line, decl_column, call_file, call_line,
                               call_column, &frame_base)) {
    Mangled func_name;
    if (mangled)
      func_name.SetValue(ConstString(mangled));
    else
      func_name.SetValue(ConstString(name));

    FunctionSP func_sp;
    std::unique_ptr<Declaration> decl_up;
    if (decl_file || decl_line || decl_column)
      decl_up = std::make_unique<Declaration>(
          decl_file ? decl_file->first->GetFile(decl_file->second)
                    : die.GetCU()->GetFile(0),
          decl_line.value_or(0), decl_column.value_or(0));

    // Supply the type _only_ if it has already been parsed
    Type *func_type = die.GetDWARF()->GetDIEToType().lookup(die.GetDIE());

    assert(func_type == nullptr || func_type != DIE_IS_BEING_PARSED);

    const user_id_t func_user_id = die.GetID();

    // The base address of the scope for any of the debugging information
    // entries listed above is given by either the DW_AT_low_pc attribute or the
    // first address in the first range entry in the list of ranges given by the
    // DW_AT_ranges attribute.
    //   -- DWARFv5, Section 2.17 Code Addresses, Ranges and Base Addresses
    //
    // If no DW_AT_entry_pc attribute is present, then the entry address is
    // assumed to be the same as the base address of the containing scope.
    //   -- DWARFv5, Section 2.18 Entry Address
    //
    // We currently don't support Debug Info Entries with
    // DW_AT_low_pc/DW_AT_entry_pc and DW_AT_ranges attributes (the latter
    // attributes are ignored even though they should be used for the address of
    // the function), but compilers also don't emit that kind of information. If
    // this becomes a problem we need to plumb these attributes separately.
    Address func_addr = func_ranges[0].GetBaseAddress();

    func_sp = std::make_shared<Function>(
        &comp_unit,
        func_user_id, // UserID is the DIE offset
        func_user_id, func_name, func_type, std::move(func_addr),
        std::move(func_ranges));

    if (func_sp) {
      if (frame_base.IsValid())
        func_sp->GetFrameBaseExpression() = frame_base;
      comp_unit.AddFunction(func_sp);
      return func_sp.get();
    }
  }
  return nullptr;
}

bool DWARFASTParserZig::CompleteTypeFromDWARF(
    const DWARFDIE &die, Type *type, const CompilerType &compiler_type) {
  if (!die || !type || !compiler_type ||
      compiler_type.GetTypeSystem() != m_ast.shared_from_this())
    return false;

  ModuleSP module_sp = die.GetDWARF()->GetObjectFile()->GetModule();
  std::lock_guard<std::recursive_mutex> guard(module_sp->GetMutex());

  // This type has been removed from GetForwardDeclCompilerTypeToDIE, which
  // prevents TypeUpdateParent from updating the parent later, so ensure the
  // parent is up to date now since it is our last chance to do so.
  GetDeclForUIDFromDWARF(die);

  llvm::SmallVector<ZigRecordField, 16> fields;
  ZigType *zig_type = m_ast.UnwrapType(compiler_type);
  switch (zig_type->GetKind()) {
  case ZigValue::Kind::Constant:
  case ZigValue::Kind::Alias:
  case ZigValue::Kind::Variable:
  case ZigValue::Kind::Function:
  case ZigValue::Kind::Data:
  case ZigValue::Kind::OnlyPossibleValue:
  case ZigValue::Kind::ComptimeInt:
  case ZigValue::Kind::ComptimeFloat:
  case ZigValue::Kind::EnumLiteral:
  case ZigValue::Kind::BoolFalse:
  case ZigValue::Kind::BoolTrue:
  case ZigValue::Kind::Int:
  case ZigValue::Kind::Float:
  case ZigValue::Kind::Null:
  case ZigValue::Kind::Payload:
  case ZigValue::Kind::Pointer:
  case ZigValue::Kind::Slice:
  case ZigValue::Kind::Tag:
  case ZigValue::Kind::Sequence:
  case ZigValue::Kind::Tuple:
  case ZigValue::Kind::Struct:
  case ZigValue::Kind::Union:
    llvm_unreachable("not a type");
  case ZigValue::Kind::TypeType:
  case ZigValue::Kind::VoidType:
  case ZigValue::Kind::NoReturnType:
  case ZigValue::Kind::ComptimeIntType:
  case ZigValue::Kind::ComptimeFloatType:
  case ZigValue::Kind::UndefinedType:
  case ZigValue::Kind::NullType:
  case ZigValue::Kind::AnyOpaqueType:
  case ZigValue::Kind::EnumLiteralType:
  case ZigValue::Kind::AnyType:
  case ZigValue::Kind::BoolType:
  case ZigValue::Kind::IntType:
  case ZigValue::Kind::FloatType:
  case ZigValue::Kind::PointerType:
  case ZigValue::Kind::OptionalType:
  case ZigValue::Kind::ErrorUnionType:
  case ZigValue::Kind::ArrayType:
  case ZigValue::Kind::VectorType:
  case ZigValue::Kind::FunctionType:
  case ZigValue::Kind::TupleType:
    llvm_unreachable("not a forward decl");
  case ZigValue::Kind::ErrorSetType:
  case ZigValue::Kind::GeneratedTagType:
  case ZigValue::Kind::EnumType:
    return true;
  case ZigValue::Kind::StructType:
  case ZigValue::Kind::PackedStructType:
  case ZigValue::Kind::UnionType:
  case ZigValue::Kind::PackedUnionType:
    for (DWARFDIE member_die : die.children()) {
      if (member_die.Tag() != DW_TAG_member)
        continue;
      const MemberAttributes member_attrs(member_die);
      Type *member_type = member_attrs.type.ResolveType();
      if (!member_type) {
        module_sp->ReportError("{0:x8}: DW_TAG_member '{1}' refers to type "
                               "{2:x16} which was unable to be parsed",
                               uint32_t(die.GetID()), member_attrs.name,
                               member_attrs.type.GetOffset());
        return false;
      }
      CompilerType member_compiler_type = member_type->GetLayoutCompilerType();
      member_compiler_type.GetCompleteType();
      ZigType *member_zig_type = m_ast.UnwrapType(member_compiler_type);
      ZigValue *member_zig_default_value;
      if (!member_attrs.is_comptime)
        member_zig_default_value = nullptr;
      else if (member_attrs.comptime_value)
        member_zig_default_value =
            ParseComptimeValue(member_attrs.comptime_value);
      else if (member_attrs.default_value.IsValid())
        member_zig_default_value =
            ParseValue(member_attrs.default_value, member_zig_type);
      else
        member_zig_default_value = m_ast.GetOnlyPossibleValue(member_zig_type);
      if ((member_zig_default_value != nullptr) != member_attrs.is_comptime)
        return false;
      fields.emplace_back(member_attrs.is_comptime,
                          ConstString(member_attrs.name), member_zig_type,
                          member_attrs.align, member_zig_default_value,
                          member_attrs.bit_offset);
    }
    break;
  case ZigValue::Kind::TaggedUnionType:
    m_ast.WrapType(llvm::cast<ZigTaggedUnionType>(zig_type)->GetTagType())
        .GetCompleteType();
    DWARFDIE part_die = die.GetFirstChild();
    if (part_die.Tag() != DW_TAG_variant_part)
      return false;
    for (DWARFDIE variant_die : part_die.children()) {
      if (variant_die.Tag() != DW_TAG_variant)
        continue;
      for (DWARFDIE member_die : variant_die.children()) {
        if (member_die.Tag() != DW_TAG_member)
          continue;
        const MemberAttributes member_attrs(member_die);
        Type *member_type = member_attrs.type.ResolveType();
        if (!member_type) {
          module_sp->ReportError("{0:x8}: DW_TAG_member '{1}' refers to type "
                                 "{2:x16} which was unable to be parsed",
                                 uint32_t(die.GetID()), member_attrs.name,
                                 member_attrs.type.GetOffset());
          return false;
        }
        CompilerType member_zig_type = member_type->GetLayoutCompilerType();
        member_zig_type.GetCompleteType();
        if (member_attrs.is_comptime || member_attrs.default_value.IsValid() ||
            member_attrs.comptime_value.IsValid())
          return false;
        fields.emplace_back(
            member_attrs.is_comptime, ConstString(member_attrs.name),
            m_ast.UnwrapType(member_zig_type), member_attrs.align, nullptr,
            member_attrs.bit_offset);
        break;
      }
    }
    break;
  }
  m_ast.SetFields(compiler_type.GetOpaqueQualType(), fields);
  return true;
}

CompilerDecl DWARFASTParserZig::GetDeclForUIDFromDWARF(const DWARFDIE &die) {
  if (!die)
    return m_ast.WrapDecl();
  if (auto [it, inserted] = m_die_to_decl.try_emplace(die.GetDIE(), nullptr);
      !inserted)
    return m_ast.WrapDecl(it->second);

  ZigDeclaration *zig_decl = nullptr;

  const dw_tag_t tag = die.Tag();
  switch (tag) {
  default:
    break;
  case DW_TAG_subprogram:
    zig_decl = llvm::dyn_cast_if_present<ZigFunction>(
        m_ast.UnwrapScope(GetDeclContextForUIDFromDWARF(die)));
    break;
  case DW_TAG_formal_parameter:
  case DW_TAG_constant:
  case DW_TAG_variable: {
    llvm::StringRef name;
    Type *type = nullptr;
    bool is_constant = tag == DW_TAG_constant;
    DWARFFormValue const_value;
    DWARFDIE comptime_value;

    DWARFAttributes attributes = die.GetAttributes();
    for (size_t i = 0; i < attributes.Size(); ++i)
      if (DWARFFormValue form_value;
          attributes.ExtractFormValueAtIndex(i, form_value))
        switch (attributes.AttributeAtIndex(i)) {
        default:
          break;
        case DW_AT_name:
          name = form_value.AsCString();
          break;
        case DW_AT_type:
          type = form_value.Reference().ResolveType();
          break;
        case DW_AT_const_expr:
          is_constant = form_value.Boolean();
          break;
        case DW_AT_const_value:
          const_value = form_value;
          break;
        case DW_AT_ZIG_comptime_value:
          comptime_value = form_value.Reference();
          break;
        }

    if (name.empty() || !type)
      break;
    CompilerDeclContext decl_ctx = GetDeclContextContainingUIDFromDWARF(die);
    ZigType *zig_type = m_ast.UnwrapType(type->GetForwardCompilerType());
    if (is_constant) {
      ZigValue *zig_const_value;
      if (comptime_value)
        zig_const_value = ParseComptimeValue(comptime_value);
      else if (const_value.IsValid())
        zig_const_value = ParseValue(const_value, zig_type);
      else
        zig_const_value = m_ast.GetOnlyPossibleValue(zig_type);
      if (!zig_const_value)
        break;
      if (ZigType *zig_const_type = llvm::dyn_cast<ZigType>(zig_const_value))
        if (llvm::isa_and_present<ZigContainer>(
                zig_const_type->GetNamespace())) {
          zig_decl = m_ast.GetAlias(decl_ctx.GetOpaqueDeclContext(),
                                    ConstString(name), zig_const_type);
          break;
        }
      zig_decl = m_ast.GetConstant(decl_ctx.GetOpaqueDeclContext(),
                                   ConstString(name), zig_const_value);
    } else
      zig_decl = m_ast.GetVariable(decl_ctx.GetOpaqueDeclContext(),
                                   ConstString(name), zig_type->AsOpaqueType());
    break;
  }
  case DW_TAG_imported_declaration: {
    Type *type =
        die.GetAttributeValueAsReferenceDIE(DW_AT_import).ResolveType();
    if (!type)
      break;
    ZigType *zig_type = m_ast.UnwrapType(type->GetForwardCompilerType());
    if (!zig_type)
      break;
    CompilerDeclContext decl_ctx = GetDeclContextContainingUIDFromDWARF(die);
    if (llvm::isa_and_present<ZigContainer>(zig_type->GetNamespace()))
      zig_decl = m_ast.GetAlias(decl_ctx.GetOpaqueDeclContext(),
                                ConstString(die.GetName()), zig_type);
    else
      zig_decl = m_ast.GetConstant(decl_ctx.GetOpaqueDeclContext(),
                                   ConstString(die.GetName()), zig_type);
    break;
  }
  case DW_TAG_enumeration_type:
  case DW_TAG_structure_type:
  case DW_TAG_union_type: {
    Type *type = die.ResolveType();
    if (!type)
      return m_ast.WrapDecl();
    ZigType *zig_type = m_ast.UnwrapType(type->GetLayoutCompilerType());
    if (!zig_type)
      break;
    if (!llvm::isa_and_present<ZigContainer>(zig_type->GetNamespace()))
      return m_ast.WrapDecl();
    CompilerDeclContext parent = GetDeclContextContainingUIDFromDWARF(die);
    if (!parent)
      break;
    m_ast.SetParentScope(zig_type, parent.GetOpaqueDeclContext());
    if (llvm::isa<ZigGeneratedTagType>(zig_type))
      return m_ast.WrapDecl();
    zig_decl = m_ast.GetConstant(parent.GetOpaqueDeclContext(),
                                 ConstString(die.GetName()), zig_type);
    break;
  }
  case DW_TAG_enumerator: {
    Type *type = die.GetParent().ResolveType();
    if (!type)
      break;
    ZigTagType *zig_type = llvm::dyn_cast_if_present<ZigTagType>(
        m_ast.UnwrapType(type->GetLayoutCompilerType()));
    if (!zig_type)
      break;
    bool is_signed =
        llvm::cast<ZigIntegralType>(zig_type->GetBackingType())->IsSigned();
    std::optional<uint64_t> value =
        die.GetAttributeValueAsOptionalUnsigned(DW_AT_const_value);
    if (!value)
      break;
    CompilerDeclContext parent = GetDeclContextContainingUIDFromDWARF(die);
    if (!parent)
      break;
    zig_decl = m_ast.GetConstant(
        parent.GetOpaqueDeclContext(), ConstString(die.GetName()),
        m_ast.GetTag(zig_type, llvm::APSInt(llvm::APInt(zig_type->GetBitSize(),
                                                        *value, is_signed),
                                            !is_signed)));
    break;
  }
  case DW_TAG_variant: {
    DWARFDIE field_die = die.GetFirstChild();
    if (field_die.Tag() != DW_TAG_member)
      break;
    DWARFDIE part_die = die.GetParent();
    if (part_die.Tag() != DW_TAG_variant_part)
      break;
    DWARFDIE discr_die = part_die.GetReferencedDIE(DW_AT_discr);
    if (discr_die.Tag() != DW_TAG_member)
      break;
    Type *tag_type = discr_die.GetReferencedDIE(DW_AT_type).ResolveType();
    if (!tag_type)
      break;
    ZigTagType *zig_tag_type = llvm::dyn_cast_if_present<ZigTagType>(
        m_ast.UnwrapType(tag_type->GetLayoutCompilerType()));
    if (!zig_tag_type)
      break;
    bool is_signed =
        llvm::cast<ZigIntegralType>(zig_tag_type->GetBackingType())->IsSigned();
    std::optional<uint64_t> value =
        die.GetAttributeValueAsOptionalUnsigned(DW_AT_discr_value);
    if (!value)
      break;
    CompilerDeclContext parent = GetDeclContextContainingUIDFromDWARF(part_die);
    if (!parent)
      break;
    zig_decl = m_ast.GetConstant(
        parent.GetOpaqueDeclContext(), ConstString(field_die.GetName()),
        m_ast.GetTag(zig_tag_type,
                     llvm::APSInt(llvm::APInt(zig_tag_type->GetBitSize(),
                                              *value, is_signed),
                                  !is_signed)));
    break;
  }
  }
  if (!zig_decl) {
    bool is_declaration = false;
    DWARFAttributes attributes = die.GetAttributes();
    for (size_t i = 0; i < attributes.Size(); ++i)
      if (DWARFFormValue form_value;
          attributes.ExtractFormValueAtIndex(i, form_value))
        switch (attributes.AttributeAtIndex(i)) {
        default:
          break;
        case DW_AT_declaration:
          is_declaration = form_value.Boolean();
          break;
        }
    if (!is_declaration)
      die.GetDWARF()->GetObjectFile()->GetModule()->ReportError(
          "[{0:x16}]: unhandled decl DIE with tag {1:x4} ({2}), please file a "
          "bug and attach the file at the start of this error message",
          die.GetOffset(), uint16_t(tag), DW_TAG_value_to_name(tag));
  }
  m_die_to_decl[die.GetDIE()] = zig_decl;
  return m_ast.WrapDecl(zig_decl);
}

void DWARFASTParserZig::EnsureAllDIEsInDeclContextHaveBeenParsed(
    CompilerDeclContext decl_ctx) {
  ZigScope *zig_scope = m_ast.UnwrapScope(decl_ctx);
  if (!zig_scope)
    return;
  for (auto it = m_decl_ctx_to_die.find(zig_scope);
       it != m_decl_ctx_to_die.end() && it->first == zig_scope;
       it = m_decl_ctx_to_die.erase(it)) {
    DWARFDIE die = it->second;
    for (DWARFDIE child_die : die.children()) {
      const dw_tag_t child_tag = child_die.Tag();
      switch (child_tag) {
      default:
        break;
      case DW_TAG_subprogram:
      case DW_TAG_constant:
      case DW_TAG_formal_parameter:
      case DW_TAG_variable:
      case DW_TAG_imported_declaration:
      case DW_TAG_enumeration_type:
      case DW_TAG_structure_type:
      case DW_TAG_union_type:
      case DW_TAG_enumerator:
        GetDeclForUIDFromDWARF(child_die);
        break;
      case DW_TAG_imported_module: {
        ZigModule *parent_module = llvm::dyn_cast<ZigModule>(zig_scope);
        ZigModule *imported_module = llvm::dyn_cast_if_present<ZigModule>(
            m_ast.UnwrapScope(GetDeclContextForUIDFromDWARF(
                child_die.GetAttributeValueAsReferenceDIE(DW_AT_import))));
        if (!parent_module || !imported_module) {
          child_die.GetDWARF()->GetObjectFile()->GetModule()->ReportError(
              "[{0:x16}]: unhandled child DIE with tag {1:x4} ({2}), please "
              "file a bug and attach the file at the start of this error "
              "message",
              child_die.GetOffset(), uint16_t(child_tag),
              DW_TAG_value_to_name(child_tag));
          break;
        }
        m_ast.GetImport(parent_module, ConstString(child_die.GetName()),
                        imported_module);
        break;
      }
      case DW_TAG_variant_part:
        for (DWARFDIE variant_die : child_die.children()) {
          if (variant_die.Tag() != DW_TAG_variant)
            continue;
          GetDeclForUIDFromDWARF(variant_die);
        }
        break;
      }
    }
    // Ensure parent to children map is populated for this module.
    for (DWARFDIE module_die : die.GetCU()->DIE().children())
      if (module_die.Tag() == DW_TAG_module)
        GetDeclContextForUIDFromDWARF(module_die);
    if (auto child_map_it = m_parent_to_children_map.find(die.GetDIE());
        child_map_it != m_parent_to_children_map.end())
      for (auto child_it = m_parent_to_children_indices[child_map_it->second],
                child_end =
                    m_parent_to_children_indices[child_map_it->second + 1];
           child_it != child_end; ++child_it)
        GetDeclForUIDFromDWARF(
            DWARFDIE(die.GetCU(), m_parent_to_children[child_it]));
  }
}

CompilerDeclContext
DWARFASTParserZig::GetDeclContextForUIDFromDWARF(const DWARFDIE &die) {
  if (!die)
    return m_ast.WrapScope();
  if (auto [it, inserted] =
          m_die_to_decl_ctx.try_emplace(die.GetDIE(), nullptr);
      !inserted)
    return m_ast.WrapScope(it->second);

  const dw_tag_t tag = die.Tag();
  switch (tag) {
  default:
    die.GetDWARF()->GetObjectFile()->GetModule()->ReportError(
        "[{0:x16}]: unhandled scope DIE with tag {1:x4} ({2}), please file a "
        "bug and attach the file at the start of this error message",
        die.GetOffset(), uint16_t(tag), DW_TAG_value_to_name(tag));
    return m_ast.WrapScope();
  case DW_TAG_module: {
    std::vector<
        std::pair<const DWARFDebugInfoEntry *, const DWARFDebugInfoEntry *>>
        parent_to_child;
    for (DWARFDIE child : die.children())
      if (DWARFDIE parent =
              child.GetAttributeValueAsReferenceDIE(DW_AT_ZIG_parent))
        if (parent.GetCU() == die.GetCU())
          parent_to_child.emplace_back(parent.GetDIE(), child.GetDIE());
    llvm::sort(parent_to_child);
    for (auto it = parent_to_child.begin(), end = parent_to_child.end();
         it != end;) {
      const DWARFDebugInfoEntry *parent = it->first;
      do
        m_parent_to_children.push_back(it->second);
      while (++it != end && it->first == parent);
      m_parent_to_children_indices.push_back(m_parent_to_children.size());
      m_parent_to_children_map[parent] =
          m_parent_to_children_indices.size() - 2;
    }

    llvm::StringRef name;
    opaque_compiler_type_t compiler_type = nullptr;
    DWARFAttributes attributes = die.GetAttributes(DWARFDIE::Recurse::no);
    for (size_t i = 0; i < attributes.Size(); ++i)
      if (DWARFFormValue form_value;
          attributes.ExtractFormValueAtIndex(i, form_value))
        switch (attributes.AttributeAtIndex(i)) {
        default:
          break;
        case DW_AT_name:
          name = form_value.AsCString();
          break;
        case DW_AT_type:
          if (Type *type = form_value.Reference().ResolveType())
            compiler_type = type->GetForwardCompilerType().GetOpaqueQualType();
          break;
        }
    ZigModule *zig_module = m_ast.GetModule(ConstString(name), compiler_type);
    LinkScopeToDIE(zig_module, die);
    return m_ast.WrapScope(zig_module);
  }
  case DW_TAG_enumeration_type:
  case DW_TAG_structure_type:
  case DW_TAG_union_type:
    if (Type *type = die.ResolveType())
      if (CompilerDeclContext decl_ctx = m_ast.GetCompilerDeclContextForType(
              type->GetForwardCompilerType()))
        return decl_ctx;
    return m_ast.WrapScope();
  case DW_TAG_subprogram:
    if (die.ResolveType())
      return m_ast.WrapScope(m_die_to_decl_ctx.at(die.GetDIE()));
    return m_ast.WrapScope();
  case DW_TAG_lexical_block:
    if (CompilerDeclContext parent =
            GetDeclContextContainingUIDFromDWARF(die)) {
      ZigBlock *zig_block = m_ast.GetBlock(parent.GetOpaqueDeclContext());
      LinkScopeToDIE(zig_block, die);
      return m_ast.WrapScope(zig_block);
    }
    return m_ast.WrapScope();
  }
}

CompilerDeclContext
DWARFASTParserZig::GetDeclContextContainingUIDFromDWARF(const DWARFDIE &die) {
  DWARFDIE parent = die.GetParent();
  switch (parent.Tag()) {
  default:
    break;
  case DW_TAG_compile_unit:
  case DW_TAG_partial_unit:
  case DW_TAG_module:
  case DW_TAG_enumeration_type:
  case DW_TAG_structure_type:
  case DW_TAG_union_type:
  case DW_TAG_lexical_block:
  case DW_TAG_subprogram:
    return GetDeclContextForUIDFromDWARF(parent);
  case DW_TAG_inlined_subroutine:
    if (DWARFDIE abs_die = parent.GetReferencedDIE(DW_AT_abstract_origin))
      return GetDeclContextForUIDFromDWARF(abs_die);
  }
  return m_ast.WrapScope();
}

std::string DWARFASTParserZig::GetDIEClassTemplateParams(DWARFDIE die) {
  return std::string();
}

size_t DWARFASTParserZig::ParseChildParameters(
    const DWARFDIE &parent_die, bool skip_artificial, bool &is_var_args,
    bool &has_generic_params, llvm::SmallVectorImpl<ZigType *> &param_types) {
  if (!parent_die)
    return 0;

  size_t arg_idx = 0;
  for (DWARFDIE die : parent_die.children()) {
    const dw_tag_t tag = die.Tag();
    switch (tag) {
    default:
      break;
    case DW_TAG_formal_parameter: {
      DWARFAttributes attributes = die.GetAttributes();
      if (attributes.Size() == 0) {
        arg_idx++;
        break;
      }

      DWARFFormValue param_type_die_form;
      bool is_artificial = false;
      for (size_t i = 0; i < attributes.Size(); ++i)
        if (DWARFFormValue form_value;
            attributes.ExtractFormValueAtIndex(i, form_value))
          switch (attributes.AttributeAtIndex(i)) {
          case DW_AT_type:
            param_type_die_form = form_value;
            break;
          case DW_AT_artificial:
            is_artificial = form_value.Boolean();
            break;
          case DW_AT_location:
          case DW_AT_const_value:
          case DW_AT_default_value:
          case DW_AT_description:
          case DW_AT_endianity:
          case DW_AT_is_optional:
          case DW_AT_segment:
          case DW_AT_variable_parameter:
          default:
          case DW_AT_abstract_origin:
          case DW_AT_sibling:
            break;
          }

      if (!skip_artificial || !is_artificial) {
        if (Type *type = param_type_die_form.Reference().ResolveType())
          param_types.push_back(
              m_ast.UnwrapType(type->GetForwardCompilerType()));
      }
      arg_idx++;
    } break;

    case DW_TAG_unspecified_parameters:
      is_var_args = true;
      break;

    case DW_TAG_template_type_parameter:
    case DW_TAG_template_value_parameter:
      has_generic_params = true;
      break;
    }
  }
  return arg_idx;
}

ZigValue *DWARFASTParserZig::ParseValue(DWARFFormValue form_value,
                                        ZigType *type) {
  if (auto block = form_value.getAsBlock())
    return m_ast.GetData(type, *block);
  return nullptr;
}

ZigValue *DWARFASTParserZig::ParseComptimeValue(const DWARFDIE &die) {
  if (!die)
    return nullptr;
  if (auto [it, inserted] =
          m_die_to_comptime_value.try_emplace(die.GetDIE(), nullptr);
      !inserted)
    return it->second;

  ZigValue *zig_value = nullptr;
  const dw_tag_t tag = die.Tag();
  switch (tag) {
  default:
    break;
  case DW_TAG_const_type:
  case DW_TAG_volatile_type:
  case DW_TAG_typedef:
  case DW_TAG_unspecified_type:
  case DW_TAG_base_type:
  case DW_TAG_pointer_type:
  case DW_TAG_array_type:
  case DW_TAG_enumeration_type:
  case DW_TAG_structure_type:
  case DW_TAG_union_type:
  case DW_TAG_subroutine_type:
    if (Type *type = die.ResolveType())
      zig_value = m_ast.UnwrapType(type->GetForwardCompilerType());
    break;
  case DW_TAG_subprogram:
    zig_value = llvm::dyn_cast_if_present<ZigFunction>(
        m_ast.UnwrapScope(GetDeclContextForUIDFromDWARF(die)));
    break;
  case DW_TAG_ZIG_comptime_value: {
    Type *type = nullptr;
    DWARFFormValue const_value;
    DWARFAttributes attributes = die.GetAttributes(DWARFDIE::Recurse::no);
    for (size_t i = 0; i < attributes.Size(); ++i)
      if (DWARFFormValue form_value;
          attributes.ExtractFormValueAtIndex(i, form_value))
        switch (attributes.AttributeAtIndex(i)) {
        default:
          break;
        case DW_AT_type:
          type = form_value.Reference().ResolveType();
          break;
        case DW_AT_const_value:
          const_value = form_value;
          break;
        }
    if (!type)
      break;
    ZigType *zig_type = m_ast.UnwrapType(type->GetForwardCompilerType());
    if (!zig_type)
      break;
    if (zig_type->HasOnePossibleValue()) {
      zig_value = m_ast.GetOnlyPossibleValue(zig_type);
      break;
    }
    switch (zig_type->GetKind()) {
    default:
      break;
    case ZigValue::Kind::ComptimeIntType:
      if (auto block = const_value.getAsBlock()) {
        llvm::APSInt int_value(UINT64_C(8) * block->size());
        LoadIntFromMemory(int_value, block->data(), block->size());
        if (m_ast.GetByteOrder() != endian::InlHostByteOrder())
          int_value = int_value.byteSwap();
        zig_value = m_ast.GetComptimeInt(int_value);
      } else if (auto const_int = const_value.getAsSignedConstant())
        zig_value = m_ast.GetComptimeInt(
            llvm::APSInt(llvm::APInt(64, *const_int, true), false));
      break;
    case ZigValue::Kind::ComptimeFloatType:
      if (auto block = const_value.getAsBlock(); block && block->size() == 16) {
        llvm::APInt int_value(UINT64_C(8) * block->size(), 0);
        LoadIntFromMemory(int_value, block->data(), block->size());
        if (m_ast.GetByteOrder() != endian::InlHostByteOrder())
          int_value = int_value.byteSwap();
        zig_value = m_ast.GetComptimeFloat(
            llvm::APFloat(llvm::APFloat::IEEEquad(), int_value));
      }
      break;
    case ZigValue::Kind::EnumLiteralType:
      if (const char *string_value = const_value.AsCString())
        zig_value = m_ast.GetEnumLiteral(ConstString(string_value));
      break;
    case ZigValue::Kind::OptionalType: {
      ZigOptionalType *zig_optional_type =
          llvm::cast<ZigOptionalType>(zig_type);
      std::optional<bool> has_value;
      ZigValue *payload = nullptr;
      for (DWARFDIE field_die : die.children()) {
        if (field_die.Tag() != DW_TAG_member)
          continue;
        const MemberAttributes field_attrs(field_die);
        if (field_attrs.name == "has_value") {
          if (has_value) {
            has_value = std::nullopt;
            break;
          }
          if (auto block = field_attrs.default_value.getAsBlock())
            has_value = any_of(*block, [](uint8_t byte) { return byte != 0; });
          if (!has_value)
            break;
        } else if (field_attrs.name == "?") {
          if (payload) {
            has_value = std::nullopt;
            break;
          }
          if (field_attrs.comptime_value)
            payload = ParseComptimeValue(field_attrs.comptime_value);
          else if (field_attrs.default_value.IsValid())
            payload = ParseValue(field_attrs.default_value,
                                 zig_optional_type->GetChildType());
          if (!payload) {
            has_value = std::nullopt;
            break;
          }
        } else {
          has_value = std::nullopt;
          break;
        }
      }
      if (has_value) {
        if (*has_value)
          zig_value = m_ast.GetPayload(zig_optional_type, payload);
        else if (!payload)
          zig_value = m_ast.GetNull(zig_optional_type);
      }
      break;
    }
    case ZigValue::Kind::ArrayType:
    case ZigValue::Kind::VectorType: {
      ZigSequenceType *zig_sequence_type =
          llvm::cast<ZigSequenceType>(zig_type);
      llvm::SmallVector<ZigValue *, 16> values;
      values.reserve(zig_sequence_type->GetLength());
      for (DWARFDIE field_die : die.children()) {
        if (field_die.Tag() != DW_TAG_member)
          continue;
        const MemberAttributes field_attrs(field_die);
        if (field_attrs.comptime_value)
          values.push_back(ParseComptimeValue(field_attrs.comptime_value));
        else if (field_attrs.default_value.IsValid())
          values.push_back(ParseValue(field_attrs.default_value,
                                      zig_sequence_type->GetChildType()));
        else {
          values.clear();
          break;
        }
      }
      if (values.size())
        zig_value = m_ast.GetSequence(zig_sequence_type, values);
      break;
    }
    case ZigValue::Kind::TupleType: {
      ZigTupleType *zig_tuple_type = llvm::cast<ZigTupleType>(zig_type);
      llvm::ArrayRef<ZigTupleField> fields = zig_tuple_type->GetFields();
      llvm::SmallVector<ZigValue *, 16> field_values;
      field_values.reserve(fields.size());
      for (const ZigTupleField &field : fields)
        if (ZigValue *comptime_value = field.GetComptimeValue())
          field_values.push_back(comptime_value);
        else if (field.GetType()->HasOnePossibleValue())
          field_values.push_back(m_ast.GetOnlyPossibleValue(field.GetType()));
        else
          field_values.push_back(nullptr);
      for (DWARFDIE field_die : die.children()) {
        if (field_die.Tag() != DW_TAG_member)
          continue;
        const MemberAttributes field_attrs(field_die);
        uint32_t field_index;
        if (!llvm::to_integer(field_attrs.name, field_index, 10) ||
            field_index >= field_values.size()) {
          field_values.clear();
          break;
        }
        ZigValue *&field_value = field_values[field_index];
        if (field_value) {
          field_values.clear();
          break;
        }
        if (field_attrs.comptime_value)
          field_value = ParseComptimeValue(field_attrs.comptime_value);
        else if (field_attrs.default_value.IsValid())
          field_value = ParseValue(field_attrs.default_value,
                                   fields[field_index].GetType());
        else {
          field_values.clear();
          break;
        }
      }
      if (field_values.size())
        zig_value = m_ast.GetTuple(zig_tuple_type, field_values);
      break;
    }
    case ZigValue::Kind::StructType: {
      ZigStructType *zig_struct_type = llvm::cast<ZigStructType>(zig_type);
      llvm::ArrayRef<ZigRecordField> fields = zig_struct_type->GetFields();
      llvm::SmallVector<ZigValue *, 16> field_values;
      field_values.reserve(fields.size());
      for (const ZigRecordField &field : fields)
        if (field.IsComptime())
          field_values.push_back(field.GetDefaultValue());
        else if (field.GetType()->HasOnePossibleValue())
          field_values.push_back(m_ast.GetOnlyPossibleValue(field.GetType()));
        else
          field_values.push_back(nullptr);
      for (DWARFDIE field_die : die.children()) {
        if (field_die.Tag() != DW_TAG_member)
          continue;
        const MemberAttributes field_attrs(field_die);
        uint32_t field_index =
            find_if(fields,
                    [&field_attrs](const ZigRecordField &field) {
                      return field.GetName() == field_attrs.name;
                    }) -
            fields.begin();
        if (field_index >= fields.size()) {
          field_values.clear();
          break;
        }
        ZigValue *&field_value = field_values[field_index];
        if (field_value) {
          field_values.clear();
          break;
        }
        if (field_attrs.comptime_value)
          field_value = ParseComptimeValue(field_attrs.comptime_value);
        else if (field_attrs.default_value.IsValid())
          field_value = ParseValue(field_attrs.default_value,
                                   fields[field_index].GetType());
        else {
          field_values.clear();
          break;
        }
      }
      if (field_values.size())
        zig_value = m_ast.GetStruct(zig_struct_type, field_values);
      break;
    }
    case ZigValue::Kind::UnionType: {
      ZigUnionType *zig_union_type = llvm::cast<ZigUnionType>(zig_type);
      llvm::ArrayRef<ZigRecordField> fields = zig_union_type->GetFields();
      for (DWARFDIE field_die : die.children()) {
        if (field_die.Tag() != DW_TAG_member)
          continue;
        if (zig_value) {
          zig_value = nullptr;
          break;
        }
        const MemberAttributes field_attrs(field_die);
        uint32_t field_index =
            find_if(fields,
                    [&field_attrs](const ZigRecordField &field) {
                      return field.GetName() == field_attrs.name;
                    }) -
            fields.begin();
        if (field_index >= fields.size())
          break;
        ZigValue *field_value;
        if (field_attrs.comptime_value)
          field_value = ParseComptimeValue(field_attrs.comptime_value);
        else if (field_attrs.default_value.IsValid())
          field_value = ParseValue(field_attrs.default_value,
                                   fields[field_index].GetType());
        else
          break;
        zig_value = m_ast.GetUnion(zig_union_type, field_index, field_value);
        if (!zig_value)
          break;
      }
      break;
    }
    }
    break;
  }
  }
  if (!zig_value)
    die.GetDWARF()->GetObjectFile()->GetModule()->ReportError(
        "[{0:x16}]: unhandled comptime value DIE with tag {1:x4} ({2}), please "
        "file a bug and attach the file at the start of this error message",
        die.GetOffset(), uint16_t(tag), DW_TAG_value_to_name(tag));
  m_die_to_comptime_value[die.GetDIE()] = zig_value;
  return zig_value;
}

void DWARFASTParserZig::LinkScopeToDIE(ZigScope *zig_scope,
                                       const DWARFDIE &die) {
  if (!zig_scope || !die)
    return;
  auto &entry = m_die_to_decl_ctx[die.GetDIE()];
  assert(!entry && "scope already linked to a die");
  entry = zig_scope;
  m_decl_ctx_to_die.emplace(zig_scope, die);
}

TypeSP DWARFASTParserZig::UpdateSymbolContextScopeForType(
    const SymbolContext &sc, const DWARFDIE &die, TypeSP type_sp) {
  if (!type_sp)
    return type_sp;

  DWARFDIE sc_parent_die = SymbolFileDWARF::GetParentSymbolContextDIE(die);
  dw_tag_t sc_parent_tag = sc_parent_die.Tag();

  SymbolContextScope *symbol_context_scope = nullptr;
  if (sc_parent_tag == DW_TAG_compile_unit ||
      sc_parent_tag == DW_TAG_partial_unit) {
    symbol_context_scope = sc.comp_unit;
  } else if (sc.function != nullptr && sc_parent_die) {
    symbol_context_scope =
        sc.function->GetBlock(true).FindBlockByID(sc_parent_die.GetID());
    if (symbol_context_scope == nullptr)
      symbol_context_scope = sc.function;
  } else {
    symbol_context_scope = sc.module_sp.get();
  }

  if (symbol_context_scope != nullptr)
    type_sp->SetSymbolContextScope(symbol_context_scope);
  return type_sp;
}

TypeAttributes::TypeAttributes(const DWARFDIE &die) {
  DWARFAttributes attributes = die.GetAttributes();
  for (size_t i = 0; i < attributes.Size(); ++i)
    if (DWARFFormValue form_value;
        attributes.ExtractFormValueAtIndex(i, form_value))
      switch (attributes.AttributeAtIndex(i)) {
      default:
        break;
      case DW_AT_artificial:
        is_artificial = form_value.Boolean();
        break;
      case DW_AT_name:
        name = form_value.AsCString();
        break;
      case DW_AT_declaration:
        is_declaration = form_value.Boolean();
        break;
      case DW_AT_decl_file:
        // die.GetCU() can differ if DW_AT_specification uses DW_FORM_ref_addr.
        decl.SetFile(
            attributes.CompileUnitAtIndex(i)->GetFile(form_value.Unsigned()));
        break;
      case DW_AT_decl_line:
        decl.SetLine(form_value.Unsigned());
        break;
      case DW_AT_decl_column:
        decl.SetColumn(form_value.Unsigned());
        break;
      case DW_AT_abstract_origin:
        abstract_origin = form_value.Reference();
        break;
      case DW_AT_signature:
        signature = form_value.Reference();
        break;
      case DW_AT_type:
        type = form_value.Reference();
        break;
      case DW_AT_ZIG_pointer_size:
        switch (form_value.Unsigned()) {
        case DW_ZIG_PTRSIZE_one:
          pointer_size = ZigPointerType::Size::One;
          break;
        case DW_ZIG_PTRSIZE_many:
          pointer_size = ZigPointerType::Size::Many;
          break;
        case DW_ZIG_PTRSIZE_slice:
          pointer_size = ZigPointerType::Size::Slice;
          break;
        case DW_ZIG_PTRSIZE_c:
          pointer_size = ZigPointerType::Size::C;
          break;
        }
        break;
      case DW_AT_ZIG_sentinel:
        sentinel = form_value;
        break;
      case DW_AT_ZIG_allowzero:
        is_allowzero = form_value.Boolean();
        break;
      case DW_AT_bit_size:
        bit_size = form_value.Unsigned();
        break;
      case DW_AT_byte_size:
        byte_size = form_value.Unsigned();
        break;
      case DW_AT_alignment:
        align = llvm::Align(form_value.Unsigned());
        break;
      case DW_AT_encoding:
        encoding = form_value.Unsigned();
        break;
      case DW_AT_GNU_vector:
        is_vector = form_value.Boolean();
        break;
      case DW_AT_address_class:
        address_class = form_value.Unsigned();
        break;
      }
  if (!decl.GetFile()) {
    DWARFDIE parent = die;
    while (parent.Tag() != DW_TAG_inlined_subroutine) {
      parent = parent.GetParent();
      if (!parent)
        break;
      auto parent_decl_file =
          parent.GetAttributeValueAsOptionalUnsigned(DW_AT_decl_file);
      if (!parent_decl_file)
        continue;
      decl.SetFile(parent.GetCU()->GetFile(*parent_decl_file));
      break;
    }
  }
}

ConstString TypeAttributes::ContainerName(llvm::StringRef kind) const {
  return ConstString(
      name.empty() ? llvm::StringRef(llvm::formatv(
                         "(unnamed {0} at {1}:{2}:{3})", kind, decl.GetFile(),
                         decl.GetLine(), decl.GetColumn()))
                   : name);
}

MemberAttributes::MemberAttributes(const DWARFDIE &die) {
  DWARFAttributes attributes = die.GetAttributes(DWARFDIE::Recurse::no);
  for (size_t i = 0; i < attributes.Size(); ++i)
    if (DWARFFormValue form_value;
        attributes.ExtractFormValueAtIndex(i, form_value))
      switch (attributes.AttributeAtIndex(i)) {
      default:
        break;
      case DW_AT_artificial:
        is_artificial = form_value.Boolean();
        break;
      case DW_AT_const_expr:
        is_comptime = form_value.Boolean();
        break;
      case DW_AT_name:
        name = form_value.AsCString();
        break;
      case DW_AT_type:
        type = form_value.Reference();
        break;
      case DW_AT_alignment:
        align = llvm::Align(form_value.Unsigned());
        break;
      case DW_AT_const_value:
      case DW_AT_default_value:
        default_value = form_value;
        break;
      case DW_AT_ZIG_comptime_value:
        comptime_value = form_value.Reference();
        break;
      case DW_AT_data_bit_offset:
        bit_offset = form_value.Unsigned();
        break;
      case DW_AT_data_member_location:
        bit_offset = form_value.Unsigned() * 8;
        break;
      }
}
