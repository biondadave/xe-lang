#include "Preprocessor.h"
#include "Ast.h"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <optional>

namespace fs = std::filesystem;

namespace xe {
namespace {

constexpr int maxDepth = 100;           ///< of includes, and of macro arguments
constexpr size_t maxTokens = 4'000'000; ///< stops macros that explode

using Tokens = std::vector<Token>;
using Names = std::set<std::string>;

struct Macro {
  bool isFunction = false, variadic = false;
  std::vector<std::string> params;
  Tokens body;
};

const std::map<std::string, std::string> unaccented = {
    {"se_definìo", "se_definio"},   {"se_no_definìo", "se_no_definio"},
    {"senò_se", "seno_se"},         {"senò", "seno"},
    {"eròr", "eror"},
};

std::optional<std::string> readFile(const std::string &path) {
  std::error_code ec;
  if (fs::is_directory(path, ec))
    return std::nullopt;
  std::ifstream in(path, std::ios::binary);
  std::string text((std::istreambuf_iterator<char>(in)), {});
  if (!in.is_open() || in.bad())
    return std::nullopt;
  return text;
}

class Preprocessor {
public:
  Preprocessor(const PreprocessorOptions &o, std::vector<Source> &s)
      : options(o), sources(s) {}

  Tokens run(const std::string &path) {
    auto text = readFile(path);
    if (!text)
      throw std::runtime_error("no riesso a lèxar '" + path + "'");
    sources.push_back({path, *text});
    std::string defines = "#definisi __XE__ 1\n";
    for (auto &d : options.defines) {
      size_t eq = d.find('=');
      defines += "#definisi " + d.substr(0, eq) + " " +
                 (eq == std::string::npos ? "1" : d.substr(eq + 1)) + "\n";
    }
    sources.push_back({"-D", defines});
    file(1);
    file(0);
    return std::move(out);
  }

private:
  const PreprocessorOptions &options;
  std::vector<Source> &sources;
  std::map<std::string, Macro> macros;
  std::set<std::string> once; ///< files that said "#una_volta"
  Tokens out;
  size_t produced = 0;
  int depth = 0, includes = 0;

  struct Condition {
    Loc loc;
    bool outer;  ///< whether the code around it is active
    bool active; ///< whether the current branch is
    bool taken;  ///< whether some branch has been
    bool inElse = false;
  };

  [[noreturn]] static void fail(Loc loc, const std::string &msg) {
    throw CompileError(loc, msg);
  }

  void count(Loc loc) {
    if (++produced > maxTokens)
      fail(loc, "le macro le vien masa grande");
  }

  // --- files and directives -------------------------------------------------
  void file(int index) {
    Tokens toks = lex(sources[index].text, index);
    std::vector<Condition> conditions;
    size_t i = 0;
    while (true) {
      bool active = conditions.empty() || conditions.back().active;
      // Text up to the next directive. Macro arguments may span lines.
      size_t start = i;
      while (toks[i].kind != Tok::End &&
             !(toks[i].kind == Tok::Hash && toks[i].startsLine))
        ++i;
      if (active)
        expand(Tokens(toks.begin() + start, toks.begin() + i), out);
      if (toks[i].kind == Tok::End)
        break;
      Token hash = toks[i++];
      Tokens line;
      while (toks[i].kind != Tok::End && !toks[i].startsLine)
        line.push_back(toks[i++]);
      if (!line.empty())
        directive(hash.loc, line, active, conditions);
    }
    if (!conditions.empty())
      fail(conditions.back().loc, "sto '#se' no'l ga el so '#fin'");
    if (index == 0)
      out.push_back(toks.back());
  }

  void directive(Loc loc, Tokens &line, bool active,
                 std::vector<Condition> &conditions) {
    std::string name = line[0].text;
    if (auto it = unaccented.find(name); it != unaccented.end())
      name = it->second;
    Tokens rest(line.begin() + 1, line.end());

    if (name == "se" || name == "se_definio" || name == "se_no_definio") {
      bool yes = active && (name == "se" ? condition(loc, rest)
                                         : macros.count(macroName(loc, rest)) ==
                                               (name == "se_definio"));
      conditions.push_back({loc, active, yes, yes});
      return;
    }
    if (name == "seno_se" || name == "seno" || name == "fin") {
      if (conditions.empty())
        fail(loc, "'#" + line[0].text + "' sensa un '#se'");
      auto &c = conditions.back();
      if (name == "fin") {
        conditions.pop_back();
        return;
      }
      if (c.inElse)
        fail(loc, "dopo '#senò' el pol vegner solo '#fin'");
      c.inElse = name == "seno";
      c.active = c.outer && !c.taken && (c.inElse || condition(loc, rest));
      c.taken |= c.active;
      return;
    }
    if (!active)
      return;
    if (name == "definisi")
      define(loc, rest);
    else if (name == "desfa")
      macros.erase(macroName(loc, rest));
    else if (name == "includi")
      include(loc, rest);
    else if (name == "una_volta")
      once.insert(identity(sources[loc.file].path));
    else if (name == "eror")
      fail(loc, spelling(rest));
    else
      fail(loc, "no conoso la diretiva '#" + line[0].text + "'");
  }

  static std::string macroName(Loc loc, const Tokens &line) {
    if (line.empty() || line[0].kind != Tok::Ident)
      fail(line.empty() ? loc : line[0].loc, "qua ghe vol el nome de na macro");
    return line[0].text;
  }

  static std::string identity(const std::string &path) {
    std::error_code ec;
    auto p = fs::weakly_canonical(path, ec);
    return ec ? path : p.string();
  }

  void include(Loc loc, Tokens line) {
    if (!line.empty() && line[0].kind == Tok::Ident) {
      Tokens expanded;
      expand(line, expanded);
      line = expanded;
    }
    std::string name;
    std::vector<fs::path> dirs;
    if (line.size() == 1 && line[0].kind == Tok::StrLit) {
      name = line[0].text;
      dirs.push_back(fs::path(sources[loc.file].path).parent_path());
    } else if (line.size() > 2 && line[0].kind == Tok::Lt &&
               line.back().kind == Tok::Gt) {
      name = spelling(Tokens(line.begin() + 1, line.end() - 1));
    } else {
      fail(loc, "'#includi' el vol \"file\" o <file>");
    }
    dirs.insert(dirs.end(), options.includeDirs.begin(),
                options.includeDirs.end());
    for (auto &dir : dirs) {
      std::string path = (dir / name).string(); // an absolute name wins
      auto text = readFile(path);
      if (!text)
        continue;
      if (once.count(identity(path)))
        return;
      if (includes >= maxDepth)
        fail(loc, "masa file che se includi un co l'altro");
      sources.push_back({path, *text});
      ++includes;
      file(sources.size() - 1);
      --includes;
      return;
    }
    fail(loc, "no trovo el file '" + name + "'");
  }

  bool condition(Loc loc, const Tokens &line) {
    auto number = [](const Token &at, int64_t n) {
      Token t;
      t.kind = Tok::IntLit;
      t.loc = at.loc;
      t.intVal = n;
      t.text = t.raw = std::to_string(n);
      return t;
    };
    Tokens known;
    for (size_t i = 0; i < line.size(); ++i) {
      if (line[i].text != "definìo" && line[i].text != "definio") {
        known.push_back(line[i]);
        continue;
      }
      bool parens = i + 1 < line.size() && line[i + 1].kind == Tok::LParen;
      size_t at = i + 1 + parens;
      if (at >= line.size() || line[at].kind != Tok::Ident ||
          (parens &&
           (at + 1 >= line.size() || line[at + 1].kind != Tok::RParen)))
        fail(line[i].loc, "'definìo' el vol el nome de na macro");
      known.push_back(number(line[i], macros.count(line[at].text)));
      i = at + parens;
    }
    Tokens expr;
    expand(known, expr);
    if (expr.empty())
      fail(loc, "qua ghe vol na condision");
    for (auto &t : expr)
      if (t.kind == Tok::Ident)
        t = number(t, 0);
    Token end;
    end.loc = loc;
    expr.push_back(end);
    return constantValue(expr) != 0;
  }

  void define(Loc loc, const Tokens &line) {
    std::string name = macroName(loc, line);
    Macro m;
    size_t i = 1;
    if (i < line.size() && line[i].kind == Tok::LParen && !line[i].spaceBefore) {
      m.isFunction = true;
      ++i;
      auto bad = [&] { fail(loc, "i paràmetri de la macro i xè scriti mal"); };
      auto kind = [&] { return i < line.size() ? line[i].kind : Tok::End; };
      while (kind() != Tok::RParen) {
        if (kind() == Tok::Ellipsis) {
          m.variadic = true;
          m.params.push_back("__ARGOMENTI__");
        } else if (kind() == Tok::Ident &&
                   std::find(m.params.begin(), m.params.end(), line[i].text) ==
                       m.params.end()) {
          m.params.push_back(line[i].text);
        } else {
          bad();
        }
        ++i;
        if (kind() == Tok::Comma && !m.variadic) {
          ++i;
          if (kind() == Tok::RParen)
            bad();
        } else if (kind() != Tok::RParen) {
          bad();
        }
      }
      ++i;
    }
    m.body.assign(line.begin() + i, line.end());
    if (!m.body.empty() && (m.body.front().kind == Tok::HashHash ||
                            m.body.back().kind == Tok::HashHash))
      fail(loc, "'##' el va in mezo a do robe");
    macros[name] = std::move(m);
  }

  // --- macro expansion ------------------------------------------------------
  // Prosser's algorithm: each token remembers which macros it came from, and
  // those are not expanded in it again.
  static bool isHidden(const Token &t) {
    return t.hidden && t.hidden->count(t.text);
  }
  static void hide(Token &t, const std::shared_ptr<const Names> &names) {
    if (!t.hidden) {
      t.hidden = names;
      return;
    }
    if (t.hidden == names)
      return;
    auto all = std::make_shared<Names>(*t.hidden);
    all->insert(names->begin(), names->end());
    t.hidden = all;
  }

  static std::string spelling(const Tokens &toks) {
    std::string s;
    for (auto &t : toks)
      s += (s.empty() || !(t.spaceBefore || t.startsLine) ? "" : " ") + t.raw;
    return s;
  }

  void expand(Tokens in, Tokens &result) {
    if (++depth > maxDepth)
      fail(in.empty() ? Loc() : in[0].loc, "masa macro una rento l'altra");
    std::reverse(in.begin(), in.end()); // the next token is at the back
    while (!in.empty()) {
      Token t = std::move(in.back());
      in.pop_back();
      if (t.kind == Tok::Ident && special(t)) {
        result.push_back(std::move(t));
        continue;
      }
      auto it = t.kind == Tok::Ident ? macros.find(t.text) : macros.end();
      if (it == macros.end() || isHidden(t) ||
          (it->second.isFunction &&
           (in.empty() || in.back().kind != Tok::LParen))) {
        if (t.kind == Tok::Bad)
          fail(t.loc, t.text);
        count(t.loc);
        result.push_back(std::move(t));
        continue;
      }
      const Macro &m = it->second;
      auto names = std::make_shared<Names>();
      if (t.hidden)
        *names = *t.hidden;
      std::vector<Tokens> args;
      if (m.isFunction) {
        Token close = arguments(t, m, in, args);
        // Only what hides both ends of the call hides the result.
        for (auto n = names->begin(); n != names->end();)
          n = close.hidden && close.hidden->count(*n) ? std::next(n)
                                                      : names->erase(n);
      }
      names->insert(t.text);
      Tokens body = substitute(m, args, t, names);
      in.insert(in.end(), std::make_move_iterator(body.rbegin()),
                std::make_move_iterator(body.rend()));
    }
    --depth;
  }

  bool special(Token &t) {
    if (t.text == "__LINEA__") {
      t.kind = Tok::IntLit;
      t.intVal = t.loc.line;
      t.text = t.raw = std::to_string(t.loc.line);
    } else if (t.text == "__FILE__") {
      t.kind = Tok::StrLit;
      t.text = sources[t.loc.file].path;
      t.raw = quoted(t.text);
    } else {
      return false;
    }
    count(t.loc);
    return true;
  }

  /// Takes "(a, b, ...)" off the input. Returns the closing parenthesis.
  Token arguments(const Token &name, const Macro &m, Tokens &in,
                  std::vector<Tokens> &args) {
    in.pop_back(); // (
    args.emplace_back();
    Token close;
    for (int open = 0;;) {
      if (in.empty())
        fail(name.loc, "manca ')' ne la macro '" + name.text + "'");
      Token t = std::move(in.back());
      in.pop_back();
      if (t.kind == Tok::RParen && open-- == 0) {
        close = t;
        break;
      }
      if (t.kind == Tok::LParen)
        ++open;
      bool rest = m.variadic && args.size() == m.params.size();
      if (t.kind == Tok::Comma && open == 0 && !rest)
        args.emplace_back();
      else
        args.back().push_back(std::move(t));
    }
    if (m.params.empty() && args.size() == 1 && args[0].empty())
      args.clear();
    if (m.variadic && args.size() + 1 == m.params.size())
      args.emplace_back(); // nothing for "..."
    if (args.size() != m.params.size())
      fail(name.loc, "la macro '" + name.text + "' la vol " +
                         std::to_string(m.params.size()) + " argomenti, no " +
                         std::to_string(args.size()));
    return close;
  }

  Tokens substitute(const Macro &m, const std::vector<Tokens> &args,
                    const Token &call,
                    const std::shared_ptr<const Names> &names) {
    auto param = [&](size_t i) {
      if (i >= m.body.size() || m.body[i].kind != Tok::Ident)
        return -1;
      auto p = std::find(m.params.begin(), m.params.end(), m.body[i].text);
      return p == m.params.end() ? -1 : static_cast<int>(p - m.params.begin());
    };
    std::map<int, Tokens> expanded;
    Tokens result;
    bool paste = false, leftEmpty = true;
    for (size_t i = 0; i < m.body.size(); ++i) {
      if (m.body[i].kind == Tok::HashHash) {
        paste = true;
        continue;
      }
      Tokens piece;
      bool space = m.body[i].spaceBefore;
      if (m.isFunction && m.body[i].kind == Tok::Hash && param(i + 1) >= 0) {
        Token s = m.body[i];
        s.kind = Tok::StrLit;
        s.text = spelling(args[param(++i)]);
        s.raw = quoted(s.text);
        piece.push_back(s);
      } else if (int p = param(i); p >= 0) {
        bool raw = paste || (i + 1 < m.body.size() &&
                             m.body[i + 1].kind == Tok::HashHash);
        if (!raw && !expanded.count(p))
          expand(args[p], expanded[p]);
        piece = raw ? args[p] : expanded[p];
      } else {
        piece.push_back(m.body[i]);
      }
      if (!piece.empty())
        piece[0].spaceBefore = space;
      size_t from = 0;
      if (paste && !leftEmpty && !piece.empty()) {
        result.back() = join(result.back(), piece[0], call.loc);
        from = 1;
      }
      leftEmpty = piece.empty() && (!paste || leftEmpty);
      paste = false;
      result.insert(result.end(), piece.begin() + from, piece.end());
      produced += piece.size();
      count(call.loc);
    }
    for (auto &t : result) {
      t.loc = call.loc; // mistakes are reported where the macro is used
      t.startsLine = false;
      hide(t, names);
    }
    if (!result.empty())
      result[0].spaceBefore = call.spaceBefore;
    return result;
  }

  static std::string quoted(const std::string &s) {
    std::string q = "\"";
    for (char c : s) {
      if (c == '"' || c == '\\')
        q += '\\';
      q += c;
    }
    return q + "\"";
  }

  static Token join(const Token &a, const Token &b, Loc loc) {
    Tokens t = lex(a.raw + b.raw, loc.file);
    if (t.size() != 2 || t[0].kind == Tok::Bad)
      fail(loc, "'##' no'l pol tacar '" + a.raw + "' co '" + b.raw + "'");
    t[0].hidden = a.hidden;
    t[0].spaceBefore = a.spaceBefore;
    return t[0];
  }
};

} // namespace

std::vector<Token> preprocess(const std::string &path,
                              const PreprocessorOptions &options,
                              std::vector<Source> &sources) {
  return Preprocessor(options, sources).run(path);
}

} // namespace xe
