#include "Ast.h"
#include <algorithm>

namespace xe {

std::string Type::str(const std::string &inner) const {
  auto named = [&](const std::string &name) {
    return (fiso ? "fiso " : "") + name + (inner.empty() || inner[0] != '(' ? "" : " ") + inner;
  };
  switch (kind) {
  case Void: return named("vodo");
  case Bool: return named("lògico");
  case Char: return named("caràtere");
  case UChar: return named("caràtere positivo");
  case Short: return named("curto");
  case UShort: return named("curto positivo");
  case Int: return named("intiero");
  case UInt: return named("intiero positivo");
  case Long: return named("longo");
  case ULong: return named("longo positivo");
  case Float: return named("galegiante");
  case Double: return named("dopio");
  case Struct:
    return named((def->isUnion ? "union " : "strutura ") +
                 (def->name.empty() ? "sensa nome" : def->name));
  case Ptr: {
    bool group = elem->kind == Array || elem->kind == Func;
    std::string star = (fiso ? "*fiso " : "*") + inner;
    return elem->str(group ? "(" + star + ")" : star);
  }
  case Array:
    return elem->str(inner + "[" + (count ? std::to_string(count) : "") + "]");
  case Func: {
    std::string list;
    for (auto *p : params)
      list += (list.empty() ? "" : ", ") + p->str();
    if (variadic)
      list += ", ...";
    return elem->str(inner + "(" + list + ")");
  }
  }
  return "?";
}

const Type *TypeTable::get(Type w) {
  for (auto &t : types)
    if (t->kind == w.kind && t->elem == w.elem && t->count == w.count &&
        t->def == w.def && t->params == w.params && t->variadic == w.variadic &&
        t->fiso == w.fiso)
      return t.get();
  types.push_back(std::make_unique<Type>(std::move(w)));
  return types.back().get();
}

const Type *TypeTable::structure(const std::string &name, bool isUnion) {
  structs.push_back(std::make_unique<StructDef>());
  StructDef *def = structs.back().get();
  def->name = name;
  def->isUnion = isUnion;
  return get({Type::Struct, nullptr, 0, def});
}

const Type *TypeTable::fiso(const Type *t) {
  if (t->fiso || t->kind == Type::Func)
    return t;
  if (t->kind == Type::Array)
    return array(fiso(t->elem), t->count);
  Type q = *t;
  q.fiso = true;
  return get(std::move(q));
}

const Type *TypeTable::plain(const Type *t) {
  if (!t->fiso)
    return t;
  Type p = *t;
  p.fiso = false;
  return get(std::move(p));
}

uint64_t Type::size() const {
  switch (kind) {
  case Bool: case Char: case UChar: return 1;
  case Short: case UShort: return 2;
  case Int: case UInt: case Float: return 4;
  case Long: case ULong: case Double: case Ptr: return 8;
  case Array: return count * elem->size();
  case Struct: return def->size;
  case Void: case Func: break;
  }
  return 0;
}

uint64_t Type::align() const {
  if (kind == Array)
    return elem->align();
  return kind == Struct ? def->align : std::max<uint64_t>(size(), 1);
}

void StructDef::finish(std::vector<Field> members) {
  auto roundUp = [](uint64_t n, uint64_t to) { return (n + to - 1) / to * to; };
  uint64_t used = 0, largest = 0; // in bits
  for (auto &f : members) {
    uint64_t unit = f.type->size() * 8;
    if (isUnion)
      used = 0;
    if (f.width < 0) {
      used = roundUp(used, f.type->align() * 8);
      f.offset = used / 8;
      used += unit;
    } else if (f.width == 0) {
      used = roundUp(used, unit); // ": 0" closes the current unit
    } else {
      hasBits = true;
      if (used / unit != (used + f.width - 1) / unit)
        used = roundUp(used, unit);
      f.offset = used / unit * (unit / 8);
      f.bit = used % unit;
      used += f.width;
    }
    if (!f.isPadding())
      align = std::max(align, f.type->align());
    else
      hasBits = true;
    largest = std::max(largest, used);
  }
  size = roundUp(roundUp(largest, 8) / 8, align);
  fields = std::move(members);
  complete = true;
}

} // namespace xe
