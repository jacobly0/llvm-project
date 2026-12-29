//===-- ZigVariable.h -------------------------------------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//

#ifndef LLDB_SOURCE_PLUGINS_TYPESYSTEM_ZIG_VARIABLEZIG_H
#define LLDB_SOURCE_PLUGINS_TYPESYSTEM_ZIG_VARIABLEZIG_H

#include "lldb/Symbol/Variable.h"

namespace lldb_private {

class ZigDeclaration;

class VariableZig : public Variable {
public:
  VariableZig(lldb::user_id_t uid, std::string name, llvm::StringRef mangled,
              const lldb::SymbolFileTypeSP &symfile_type_sp,
              lldb::ValueType scope, SymbolContextScope *owner_scope,
              const RangeList &scope_range, Declaration *decl,
              const DWARFExpressionList &location, bool external,
              bool artificial, bool location_is_constant_data,
              bool static_member);

  ~VariableZig() override = default;

  ZigDeclaration *GetZigDecl();

  lldb::ValueObjectSP
  CreateValueObject(ExecutionContextScope *exe_scope) override;
};

} // namespace lldb_private

#endif // LLDB_SOURCE_PLUGINS_TYPESYSTEM_ZIG_VARIABLEZIG_H
