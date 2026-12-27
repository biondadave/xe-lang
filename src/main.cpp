// xec: the xè compiler driver.
#include "CodeGen.h"
#include <iostream>
#include <llvm/ExecutionEngine/Orc/LLJIT.h>
#include <llvm/IR/LegacyPassManager.h>
#include <llvm/MC/TargetRegistry.h>
#include <llvm/Passes/PassBuilder.h>
#include <llvm/Support/FileSystem.h>
#include <llvm/Support/Path.h>
#include <llvm/Support/Program.h>
#include <llvm/Support/TargetSelect.h>
#include <llvm/Support/raw_ostream.h>
#include <llvm/Target/TargetMachine.h>
#include <llvm/Target/TargetOptions.h>
#include <llvm/TargetParser/Host.h>

namespace {

const char *usage = R"(xec - el conpilador de la lengua xè

  xec file.xe [-o programa]     conpila e liga
  xec --run file.xe [arg...]    conpila e fa corar sùito

  -o FILE         dove scrìvar el risultà
  -c              solo el file ogeto (.o)
  -S              solo l'assembly (.s)
  --ir            solo l'IR de LLVM (.ll)
  -O0 -O1 -O2 -O3 quanto otimixar (de solito -O2)
  -I CARTELA      dove sercar i file de '#includi'
  -D NOME[=VAL]   come '#definisi NOME VAL'
  -g              informasion par el debugger (mejo co -O0)
  -lNOME, *.o, *.a, *.so   pasai cusì come che i xè al linker
  -h, --help      sto testo
)";

enum class Output { Program, Object, Assembly, IR, Run };

struct Options {
  Output output = Output::Program;
  int level = 2;
  std::string input, out;
  std::vector<std::string> link, args;
  xe::PreprocessorOptions preprocessor;
  bool debug = false;
};

[[noreturn]] void die(const std::string &msg) {
  std::cerr << "xec: eròr: " << msg << "\n";
  std::exit(1);
}

Options parseArgs(int argc, char **argv) {
  Options o;
  for (int i = 1; i < argc; ++i) {
    std::string a = argv[i];
    if (a == "-h" || a == "--help") {
      std::cout << usage;
      std::exit(0);
    } else if (a == "-o") {
      if (++i == argc)
        die("dopo '-o' ghe vol un nome");
      o.out = argv[i];
    } else if (a.compare(0, 2, "-I") == 0 || a.compare(0, 2, "-D") == 0) {
      std::string value = a.substr(2);
      if (value.empty()) {
        if (++i == argc)
          die("dopo '" + a + "' ghe vol un nome");
        value = argv[i];
      }
      auto &p = o.preprocessor;
      (a[1] == 'I' ? p.includeDirs : p.defines).push_back(value);
    } else if (a == "-g") {
      o.debug = true;
    } else if (a == "-c") {
      o.output = Output::Object;
    } else if (a == "-S") {
      o.output = Output::Assembly;
    } else if (a == "--ir") {
      o.output = Output::IR;
    } else if (a == "--run") {
      o.output = Output::Run;
    } else if (a.size() == 3 && a.compare(0, 2, "-O") == 0 && a[2] >= '0' &&
               a[2] <= '3') {
      o.level = a[2] - '0';
    } else if (a.compare(0, 2, "-l") == 0 || a.ends_with(".o") ||
               a.ends_with(".a") || a.ends_with(".so")) {
      o.link.push_back(a);
    } else if (a.size() > 1 && a[0] == '-') {
      die("no conoso l'opsion '" + a + "'");
    } else if (!o.input.empty()) {
      die("un file a la volta: '" + o.input + "' o '" + a + "'?");
    } else {
      o.input = a;
      if (o.output == Output::Run) { // the rest belongs to the program
        o.args.assign(argv + i + 1, argv + argc);
        break;
      }
    }
  }
  if (o.input.empty()) {
    std::cerr << usage;
    std::exit(1);
  }
  if (o.output == Output::Run && !o.link.empty())
    die("co '--run' no se pol ligar altri file");
  return o;
}

void report(const std::vector<xe::Source> &sources, const xe::CompileError &e) {
  auto &[path, source] = sources[e.loc.file];
  size_t start = 0;
  for (int line = 1; line < e.loc.line; ++line)
    start = source.find('\n', start) + 1;
  std::string text = source.substr(start, source.find('\n', start) - start);
  for (char &c : text)
    if (c == '\t' || c == '\r')
      c = ' ';
  std::cerr << path << ":" << e.loc.line << ":" << e.loc.col
            << ": eròr: " << e.what() << "\n  " << text << "\n  "
            << std::string(e.loc.col - 1, ' ') << "^\n";
}

std::unique_ptr<llvm::TargetMachine> hostMachine(int level) {
  llvm::Triple triple(llvm::sys::getDefaultTargetTriple());
  std::string error;
  auto *target = llvm::TargetRegistry::lookupTarget(triple, error);
  if (!target)
    die(error);
  return std::unique_ptr<llvm::TargetMachine>(target->createTargetMachine(
      triple, "", "", llvm::TargetOptions(), llvm::Reloc::PIC_, std::nullopt,
      static_cast<llvm::CodeGenOptLevel>(level)));
}

void optimise(llvm::Module &m, llvm::TargetMachine &machine, int level) {
  llvm::LoopAnalysisManager lam;
  llvm::FunctionAnalysisManager fam;
  llvm::CGSCCAnalysisManager cgam;
  llvm::ModuleAnalysisManager mam;
  llvm::PassBuilder pb(&machine);
  pb.registerModuleAnalyses(mam);
  pb.registerCGSCCAnalyses(cgam);
  pb.registerFunctionAnalyses(fam);
  pb.registerLoopAnalyses(lam);
  pb.crossRegisterProxies(lam, fam, cgam, mam);
  const llvm::OptimizationLevel levels[] = {
      llvm::OptimizationLevel::O0, llvm::OptimizationLevel::O1,
      llvm::OptimizationLevel::O2, llvm::OptimizationLevel::O3};
  auto passes = level == 0
                    ? pb.buildO0DefaultPipeline(levels[0])
                    : pb.buildPerModuleDefaultPipeline(levels[level]);
  passes.run(m, mam);
}

void emit(llvm::Module &m, llvm::TargetMachine &machine, Output kind,
          const std::string &path) {
  std::error_code ec;
  llvm::raw_fd_ostream os(path, ec);
  if (ec)
    die("no riesso a scrìvar '" + path + "': " + ec.message());
  if (kind == Output::IR) {
    m.print(os, nullptr);
  } else {
    llvm::legacy::PassManager pm;
    if (machine.addPassesToEmitFile(pm, os, nullptr,
                                    kind == Output::Assembly
                                        ? llvm::CodeGenFileType::AssemblyFile
                                        : llvm::CodeGenFileType::ObjectFile))
      die("sto calcolador no'l sa far sto tipo de file");
    pm.run(m);
  }
  os.close();
  if (os.has_error()) {
    std::string why = os.error().message();
    os.clear_error();
    die("no riesso a scrìvar '" + path + "': " + why);
  }
}

void link(const std::string &object, const std::string &out,
          const std::vector<std::string> &extra) {
  auto cc = llvm::sys::findProgramByName("cc");
  if (!cc)
    die("par ligar el programa ghe vol 'cc' (gcc o clang)");
  std::vector<llvm::StringRef> args = {*cc, object};
  args.insert(args.end(), extra.begin(), extra.end());
  args.insert(args.end(), {"-lm", "-o", out});
  std::string error;
  if (llvm::sys::ExecuteAndWait(*cc, args, std::nullopt, {}, 0, 0, &error)) {
    llvm::sys::fs::remove(object);
    die("el linker no'l ghe la ga fata" + (error.empty() ? "" : ": " + error));
  }
}

int runNow(std::unique_ptr<llvm::Module> m,
           std::unique_ptr<llvm::LLVMContext> ctx, const Options &o) {
  auto check = [](llvm::Error e) {
    if (e)
      die(llvm::toString(std::move(e)));
  };
  auto jit = llvm::orc::LLJITBuilder().create();
  if (!jit)
    check(jit.takeError());
  check((*jit)->addIRModule(
      llvm::orc::ThreadSafeModule(std::move(m), std::move(ctx))));
  auto entry = (*jit)->lookup("main");
  if (!entry)
    check(entry.takeError());

  std::vector<std::string> args = o.args;
  args.insert(args.begin(), o.input);
  std::vector<char *> argv;
  for (auto &a : args)
    argv.push_back(a.data());
  argv.push_back(nullptr);
  int status = entry->toPtr<int (*)(int, char **)>()(args.size(), argv.data());
  // Leave through exit() so that C output buffers are flushed before the JIT
  // memory they may still refer to goes away.
  std::exit(status);
}

} // namespace

int main(int argc, char **argv) {
  Options o = parseArgs(argc, argv);
  std::vector<xe::Source> sources;

  llvm::InitializeNativeTarget();
  llvm::InitializeNativeTargetAsmPrinter();
  auto machine = hostMachine(o.level);
  auto ctx = std::make_unique<llvm::LLVMContext>();
  auto module = std::make_unique<llvm::Module>(o.input, *ctx);
  module->setTargetTriple(machine->getTargetTriple());
  module->setDataLayout(machine->createDataLayout());

  try {
    auto program =
        xe::parse(xe::preprocess(o.input, o.preprocessor, sources));
    xe::generate(*program, *module, sources, o.debug);
  } catch (const xe::CompileError &e) {
    report(sources, e);
    return 1;
  } catch (const std::exception &e) {
    die(e.what());
  }

  auto *entry = module->getFunction("main");
  bool needsMain = o.output == Output::Run ||
                   (o.output == Output::Program && o.link.empty());
  if (needsMain && (!entry || entry->empty()))
    die("manca la funsion 'prinsipal'");

  optimise(*module, *machine, o.level);
  if (o.output == Output::Run)
    return runNow(std::move(module), std::move(ctx), o);

  if (o.out.empty()) {
    const char *ext[] = {"", ".o", ".s", ".ll"};
    llvm::SmallString<128> name(llvm::sys::path::filename(o.input));
    llvm::sys::path::replace_extension(name, ext[static_cast<int>(o.output)]);
    o.out = std::string(name);
  }
  if (o.out == o.input)
    die("el risultà el scrivarìa sora '" + o.input + "': dòpara '-o'");
  if (o.output != Output::Program) {
    emit(*module, *machine, o.output, o.out);
    return 0;
  }
  llvm::SmallString<128> object;
  if (auto ec = llvm::sys::fs::createTemporaryFile("xec", "o", object))
    die(ec.message());
  emit(*module, *machine, Output::Object, std::string(object));
  link(std::string(object), o.out, o.link);
  llvm::sys::fs::remove(object);
  return 0;
}
