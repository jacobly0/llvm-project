//===-- ValueObjectVariableZig.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#include "ValueObjectVariableZig.h"

#include "TypeSystemZig.h"
#include "VariableZig.h"
#include "ZigValue.h"

#include "lldb/Symbol/SymbolFile.h"
#include "lldb/Symbol/Variable.h"
#include "lldb/Utility/StreamString.h"

using namespace lldb;
using namespace lldb_private;

ValueObjectVariableZig::ValueObjectVariableZig(
    ExecutionContextScope *exe_scope, ValueObjectManager &manager,
    const std::shared_ptr<VariableZig> &var_sp)
    : ValueObjectVariable(exe_scope, manager, var_sp) {
  ZigDeclaration *zig_decl = var_sp->GetZigDecl();
  if (!zig_decl)
    return;
  StreamString s;
  if (var_sp->IsStaticMember())
    if (ZigScope *zig_parent = zig_decl->GetParent())
      s << zig_parent->GetQualifiedName() << '.';
  TypeSystemZig::PrintIdentifier(zig_decl->GetName(), s);
  m_name = s.GetString();
}

llvm::Expected<uint32_t>
ValueObjectVariableZig::CalculateNumChildren(uint32_t max) {
  if (ZigConstant *zig_constant = llvm::dyn_cast_if_present<ZigConstant>(
          GetVariableZig()->GetZigDecl()))
    return zig_constant->GetTypeSystem()->GetValueNumChildren(
        zig_constant->GetValue(), max);
  return ValueObjectVariable::CalculateNumChildren(max);
}

lldb::ValueObjectSP
ValueObjectVariableZig::Create(ExecutionContextScope *exe_scope,
                               const std::shared_ptr<VariableZig> &var_sp) {
  auto manager_sp = ValueObjectManager::Create();
  return (new ValueObjectVariableZig(exe_scope, *manager_sp, var_sp))->GetSP();
}
