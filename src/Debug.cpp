#include "Debug.h"
#include <llvm/BinaryFormat/Dwarf.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>

namespace dwarf = llvm::dwarf;

namespace xe {

Debug::Debug(llvm::Module &module, const std::vector<Source> &sources,
             TypeTable &table)
    : table(table), di(module) {
  for (auto &s : sources) {
    llvm::SmallString<256> path(s.path);
    llvm::sys::fs::make_absolute(path);
    files.push_back(di.createFile(llvm::sys::path::filename(path),
                                  llvm::sys::path::parent_path(path)));
  }
  // Debuggers have never heard of xè, but they know how to show C.
  unit = di.createCompileUnit(
      dwarf::DW_LANG_C11, files[0], "xec", false, "", 0, "",
      llvm::DICompileUnit::FullDebug, 0, true, false,
      llvm::DICompileUnit::DebugNameTableKind::None);
  module.addModuleFlag(llvm::Module::Warning, "Debug Info Version",
                       llvm::DEBUG_METADATA_VERSION);
  module.addModuleFlag(llvm::Module::Max, "Dwarf Version", 5);
}

llvm::DIType *Debug::type(const Type *t) {
  if (t->kind == Type::Void && !t->fiso)
    return nullptr;
  if (auto it = types.find(t); it != types.end())
    return it->second;
  auto *d = makeType(t);
  return types[t] = d;
}

llvm::DIType *Debug::makeType(const Type *t) {
  if (t->fiso)
    return di.createQualifiedType(dwarf::DW_TAG_const_type,
                                  type(table.plain(t)));
  auto basic = [&](unsigned encoding) {
    return di.createBasicType(t->str(), t->size() * 8, encoding);
  };
  switch (t->kind) {
  case Type::Bool: return basic(dwarf::DW_ATE_boolean);
  case Type::Char: return basic(dwarf::DW_ATE_signed_char);
  case Type::UChar: return basic(dwarf::DW_ATE_unsigned_char);
  case Type::Short: case Type::Int: case Type::Long:
    return basic(dwarf::DW_ATE_signed);
  case Type::UShort: case Type::UInt: case Type::ULong:
    return basic(dwarf::DW_ATE_unsigned);
  case Type::Float: case Type::Double: return basic(dwarf::DW_ATE_float);
  case Type::Ptr: return di.createPointerType(type(t->elem), 64);
  case Type::Array:
    return di.createArrayType(
        t->size() * 8, t->align() * 8, type(t->elem),
        di.getOrCreateArray(di.getOrCreateSubrange(0, t->count)));
  case Type::Struct: return structure(t);
  case Type::Func: {
    std::vector<llvm::Metadata *> list = {type(t->elem)};
    for (auto *p : t->params)
      list.push_back(type(p));
    if (t->variadic)
      list.push_back(di.createUnspecifiedParameter());
    return di.createSubroutineType(di.getOrCreateTypeArray(list));
  }
  case Type::Void: break;
  }
  return nullptr;
}

llvm::DIType *Debug::structure(const Type *t) {
  auto &def = *t->def;
  unsigned tag =
      def.isUnion ? dwarf::DW_TAG_union_type : dwarf::DW_TAG_structure_type;
  if (!def.complete)
    return di.createForwardDecl(tag, def.name, unit, files[0], 0);
  // A stand-in, because the fields may point back to the structure.
  auto *standIn = di.createReplaceableCompositeType(tag, def.name, unit,
                                                    files[0], 0);
  types[t] = standIn;
  std::vector<llvm::Metadata *> fields;
  for (auto &f : def.fields) {
    if (f.isPadding())
      continue;
    auto none = llvm::DINode::FlagZero;
    uint64_t at = f.offset * 8;
    if (f.width > 0)
      fields.push_back(di.createBitFieldMemberType(unit, f.name, files[0], 0,
                                                   f.width, at + f.bit, at,
                                                   none, type(f.type)));
    else
      fields.push_back(di.createMemberType(unit, f.name, files[0], 0,
                                           f.type->size() * 8,
                                           f.type->align() * 8, at, none,
                                           type(f.type)));
  }
  auto list = di.getOrCreateArray(fields);
  auto none = llvm::DINode::FlagZero;
  llvm::DICompositeType *real =
      def.isUnion
          ? di.createUnionType(unit, def.name, files[0], 0, def.size * 8,
                               def.align * 8, none, list)
          : di.createStructType(unit, def.name, files[0], 0, def.size * 8,
                                def.align * 8, none, nullptr, list);
  types[t] = real;
  return di.replaceTemporary(llvm::TempMDNode(standIn), real);
}

void Debug::beginFunction(llvm::Function *fn, const FuncDecl &d) {
  auto flags = llvm::DISubprogram::SPFlagDefinition;
  if (d.isStatic)
    flags |= llvm::DISubprogram::SPFlagLocalToUnit;
  auto *sp = di.createFunction(
      files[d.loc.file], d.name, fn->getName(), files[d.loc.file], d.loc.line,
      llvm::cast<llvm::DISubroutineType>(type(d.type)), d.loc.line,
      llvm::DINode::FlagPrototyped, flags);
  fn->setSubprogram(sp);
  scopes = {sp};
}

void Debug::push(llvm::IRBuilder<> &b) {
  if (scopes.empty())
    return;
  auto loc = b.getCurrentDebugLocation();
  auto *file = scopes.back()->getFile();
  scopes.push_back(di.createLexicalBlock(scopes.back(), file,
                                         loc ? loc.getLine() : 0,
                                         loc ? loc.getCol() : 0));
}

void Debug::pop() {
  if (!scopes.empty())
    scopes.pop_back();
}

llvm::DebugLoc Debug::location(Loc loc) const {
  if (scopes.empty())
    return {};
  llvm::DIScope *scope = scopes.back();
  auto &ctx = scope->getContext();
  if (scope->getFile() != files[loc.file]) // code that came from "#includi"
    scope = llvm::DILexicalBlockFile::get(ctx, scope, files[loc.file], 0);
  return llvm::DILocation::get(ctx, loc.line, loc.col, scope);
}

void Debug::global(llvm::GlobalVariable *v, const VarDecl &d,
                   const std::string &name) {
  llvm::DIScope *scope = unit;
  if (!scopes.empty())
    scope = scopes.front(); // LLVM wants the function here, not a block of it
  v->addDebugInfo(di.createGlobalVariableExpression(
      scope, name, "", files[d.loc.file], d.loc.line, type(d.type),
      v->hasLocalLinkage()));
}

void Debug::local(llvm::Value *address, const std::string &name, const Type *t,
                  Loc loc, unsigned param, llvm::BasicBlock *block) {
  auto *file = files[loc.file];
  auto *var = param ? di.createParameterVariable(scopes.front(), name, param,
                                                 file, loc.line, type(t), true)
                    : di.createAutoVariable(scopes.back(), name, file, loc.line,
                                            type(t), true);
  auto *at = param ? llvm::DILocation::get(block->getContext(), loc.line,
                                           loc.col, scopes.front())
                   : location(loc).get();
  di.insertDeclare(address, var, di.createExpression(), at, block);
}

} // namespace xe
