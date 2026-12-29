//===-- VariableZig.cpp ---------------------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "VariableZig.h"

#include "TypeSystemZig.h"
#include "ValueObjectVariableZig.h"
#include "ValueObjectZig.h"
#include "ZigValue.h"

using namespace lldb;
using namespace lldb_private;

VariableZig::VariableZig(user_id_t uid, std::string name,
                         llvm::StringRef mangled,
                         const SymbolFileTypeSP &symfile_type_sp,
                         ValueType scope, SymbolContextScope *owner_scope,
                         const RangeList &scope_range, Declaration *decl,
                         const DWARFExpressionList &location, bool external,
                         bool artificial, bool location_is_constant_data,
                         bool static_member)
    : Variable(uid, std::move(name), mangled, symfile_type_sp, scope,
               owner_scope, scope_range, decl, location, external, artificial,
               location_is_constant_data, static_member) {}

ZigDeclaration *VariableZig::GetZigDecl() {
  CompilerDecl decl = GetDecl();
  TypeSystemZig *type_system =
      llvm::dyn_cast_if_present<TypeSystemZig>(decl.GetTypeSystem());
  if (!type_system)
    return nullptr;
  return type_system->UnwrapDecl(decl);
}

ValueObjectSP VariableZig::CreateValueObject(ExecutionContextScope *exe_scope) {
  ZigConstant *zig_constant =
      llvm::dyn_cast_if_present<ZigConstant>(GetZigDecl());
  if (!zig_constant)
    return ValueObjectVariableZig::Create(exe_scope,
                                          {shared_from_this(), this});
  ValueObjectSP value(
      ValueObjectZig::Create(exe_scope, zig_constant->GetValue()));
  value->SetName(GetName().str());
  return value;
}
