#include "excheck/analysis.hpp"
#include "excheck/detail/clang_string.hpp"
#include "excheck/scope.hpp"
#include <clang-c/CXCompilationDatabase.h>

#include <algorithm>
#include <charconv>
#include <condition_variable>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {
using namespace xc;
namespace fs = std::filesystem;
using std::string;
using std::vector;

struct Input { fs::path file, directory; vector<string> flags; };
struct Index {
    CXIndex index = clang_createIndex(0, 0);
    ~Index() { if (index) clang_disposeIndex(index); }
};
struct TranslationUnit {
    CXTranslationUnit tu{};
    ~TranslationUnit() { if (tu) clang_disposeTranslationUnit(tu); }
};
struct Database {
    CXCompilationDatabase db;
    CXCompileCommands commands;
    ~Database() {
        clang_CompileCommands_dispose(commands);
        clang_CompilationDatabase_dispose(db);
    }
};
bool cppSource(const fs::path& file) {
    static const std::set<string> exts{".c++", ".cc", ".cpp", ".cxx", ".C", ".cppm", ".ixx"};
    return exts.contains(file.extension().string());
}
vector<Input> databaseInputs(const fs::path& path, const std::set<fs::path>& requested) {
    CXCompilationDatabase_Error error;
    auto db = clang_CompilationDatabase_fromDirectory(path.string().c_str(), &error);
    if (error != CXCompilationDatabase_NoError || !db)
        throw std::runtime_error("cannot open compilation database in " + path.string());
    Database d{db, clang_CompilationDatabase_getAllCompileCommands(db)};
    std::set<fs::path> seen;
    vector<Input> result;
    for (unsigned i = 0; i < clang_CompileCommands_getSize(d.commands); ++i) {
        auto cmd = clang_CompileCommands_getCommand(d.commands, i);
        fs::path dir = fs::absolute(str(clang_CompileCommand_getDirectory(cmd)));
        auto file = fs::weakly_canonical(dir / str(clang_CompileCommand_getFilename(cmd)));
        if (requested.empty() ? !cppSource(file) : !requested.contains(file)) continue;
        Input input{file, dir, {}};
        auto count = clang_CompileCommand_getNumArgs(cmd);
        for (unsigned j = 1; j < count; ++j) {
            auto arg = str(clang_CompileCommand_getArg(cmd, j));
            if (j == 1 && (fs::path(str(clang_CompileCommand_getArg(cmd, 0))).filename() == "ccache" ||
                           fs::path(str(clang_CompileCommand_getArg(cmd, 0))).filename() == "sccache")) continue;
            if (arg == "-o" || arg == "-MF" || arg == "-MT" || arg == "-MQ" || arg == "-MJ") { ++j; continue; }
            if (arg == "-c" || arg == "-MD" || arg == "-MMD" || arg == "-MP" || arg == "--") continue;
            if (!arg.empty() && arg.front() != '-' && fs::weakly_canonical(dir / arg) == file) continue;
            input.flags.push_back(std::move(arg));
        }
        result.push_back(std::move(input));
        seen.insert(file);
    }
    for (auto& f : requested)
        if (!seen.contains(f)) throw std::runtime_error("no compile command for " + f.string());
    return result;
}
string parse(CXIndex index, Checker& unit, const Input& input, const vector<string>& extra) {
    vector<string> flags{"-x", "c++", "-std=c++20", "-working-directory=" + input.directory.string()};
    flags.insert(flags.end(), input.flags.begin(), input.flags.end());
    flags.insert(flags.end(), extra.begin(), extra.end());
    vector<const char*> args;
    for (auto& f : flags) args.push_back(f.c_str());
    TranslationUnit parsed;
    auto error = clang_parseTranslationUnit2(index, input.file.string().c_str(), args.data(),
                                             static_cast<int>(args.size()), nullptr, 0,
                                             CXTranslationUnit_None, &parsed.tu);
    auto tu = parsed.tu;
    std::ostringstream errors;
    if (error != CXError_Success || !tu) {
        errors << "excheck: cannot parse " << input.file << " (libclang " << error << ")\n";
        return errors.str();
    }
    bool ok = true;
    for (unsigned i = 0; i < clang_getNumDiagnostics(tu); ++i) {
        auto d = clang_getDiagnostic(tu, i);
        if (clang_getDiagnosticSeverity(d) >= CXDiagnostic_Error) {
            errors << str(clang_formatDiagnostic(d, clang_defaultDiagnosticDisplayOptions())) << '\n';
            ok = false;
        }
        clang_disposeDiagnostic(d);
    }
    if (ok) unit.index(tu);
    return errors.str();
}

size_t jobCount(std::string_view value) {
    size_t count{};
    auto [end, error] = std::from_chars(value.data(), value.data() + value.size(), count);
    if (error != std::errc{} || end != value.data() + value.size() || count == 0)
        throw std::runtime_error("--jobs requires a positive integer");
    return count;
}

bool indexProject(Checker& project, const vector<Input>& inputs, const vector<string>& flags, size_t jobs) {
    std::mutex mutex;
    std::condition_variable turn;
    size_t next = 0, toMerge = 0;
    bool parsed = true;
    std::exception_ptr failure;
    auto worker = [&] {
        try {
            Index index;
            if (!index.index) throw std::runtime_error("cannot create libclang index");
            for (;;) {
                size_t id;
                {
                    std::lock_guard lock(mutex);
                    if (failure || next == inputs.size()) return;
                    id = next++;
                }
                auto unit = project.makeUnit();
                auto errors = parse(index.index, unit, inputs[id], flags);
                // parse() already released the AST. Keep at most one waiting
                // summary per worker and merge in compilation database order.
                {
                    std::unique_lock lock(mutex);
                    turn.wait(lock, [&] { return failure || id == toMerge; });
                    if (failure) return;
                    if (errors.empty()) project.merge(std::move(unit));
                    else { std::cerr << errors; parsed = false; }
                    ++toMerge;
                }
                turn.notify_all();
            }
        } catch (...) {
            {
                std::lock_guard lock(mutex);
                if (!failure) failure = std::current_exception();
            }
            turn.notify_all();
        }
    };
    {
        vector<std::jthread> workers;
        for (size_t i = 1; i < std::min(jobs, inputs.size()); ++i) workers.emplace_back(worker);
        worker();
    }
    if (failure) std::rethrow_exception(failure);
    return parsed;
}
void printAt(const Location& at) {
    std::cerr << at.file << ':' << at.line << ':' << at.column << ": ";
}

void setWarningOption(WarningOptions& warnings, const string& flag) {
    if (flag == "-Wall" || flag == "-Wno-all") {
        warnings.allEnabled = flag == "-Wall";
    } else if (flag == "-Werror" || flag == "-Wno-error") {
        warnings.allAsErrors = flag == "-Werror";
    } else if (flag == "-Wmissing-contract" || flag == "-Wno-missing-contract") {
        warnings.missingContract = flag == "-Wmissing-contract";
    } else if (flag == "-Werror=missing-contract") {
        warnings.missingContract = true;
        warnings.missingContractAsError = true;
    } else if (flag == "-Wno-error=missing-contract") {
        warnings.missingContractAsError = false;
    } else {
        throw std::runtime_error("unknown warning option " + flag);
    }
}
}
int main(int argc, char** argv) try {
    using namespace xc;
    AnalysisOptions options;
    auto& root = options.root;
    root = fs::current_path();
    fs::path db;
    std::set<fs::path> sources;
    vector<string> flags;
    size_t jobs = 1;
    for (int i = 1; i < argc; ++i) {
        string a = argv[i];
        if (a == "--help" || a == "-h") {
            std::cout << "Usage: excheck [OPTIONS] [-p BUILD_DIR] [FILES...] [-- CLANG_FLAGS...]\n"
                         "Checks declared exception contracts under the project root.\n"
                         "--root DIR: project source tree.\n"
                         "--external-dir DIR: mark a dependency directory as external (relative to --root, repeatable).\n"
                         "--external-mode noexcept-only|ignore: check external calls for noexcept (default) or ignore their effects.\n"
                         "--suppress=EX007: silence escaping unknown external exceptions for this run.\n"
                         "-Wmissing-contract / -Wno-missing-contract: warn for missing contracts (default: off).\n"
                         "-Wall / -Wno-all: enable or disable all Excheck warning groups.\n"
                         "-Werror / -Wno-error: treat enabled warnings as errors or warnings.\n"
                         "-Werror=missing-contract: enable the missing-contract warning as an error.\n"
                         "-Wno-error=missing-contract: keep the group at warning level when enabled.\n"
                         "-j N, --jobs N: at most N translation units in parallel (default: 1).\n"
                         "Exit 0: no errors (warnings allowed), 1: checker errors, 2: input/parse error.\n";
            return 0;
        }
        if (a == "--") { for (++i; i < argc; ++i) flags.emplace_back(argv[i]); break; }
        if (a.starts_with("-W")) {
            setWarningOption(options.warnings, a);
            continue;
        }
        auto valueOf = [&](const string& flag) -> std::optional<string> {
            if (a.starts_with(flag + "=")) {
                if (a.size() == flag.size() + 1) throw std::runtime_error("missing value for " + flag);
                return a.substr(flag.size() + 1);
            }
            if (a != flag) return std::nullopt;
            if (++i == argc || !*argv[i] || argv[i][0] == '-') throw std::runtime_error("missing value for " + flag);
            return argv[i];
        };
        if (auto dir = valueOf("--external-dir")) options.externalDirs.emplace_back(*dir);
        else if (auto mode = valueOf("--external-mode")) {
            if (*mode == "noexcept-only") options.externalMode = ExternalMode::noexceptOnly;
            else if (*mode == "ignore") options.externalMode = ExternalMode::ignore;
            else throw std::runtime_error("--external-mode expects noexcept-only or ignore");
        } else if (auto code = valueOf("--suppress")) {
            if (*code != "EX007") throw std::runtime_error("--suppress expects EX007");
            options.suppressExternal = true;
        } else if (a == "-j" || a == "--jobs") {
            if (++i == argc) throw std::runtime_error("--jobs requires a positive integer");
            jobs = jobCount(argv[i]);
        } else if (a.starts_with("-j")) jobs = jobCount(std::string_view(a).substr(2));
        else if (a.starts_with("--jobs=")) jobs = jobCount(std::string_view(a).substr(7));
        else if (a == "-p" || a == "--root") {
            if (++i == argc) throw std::runtime_error("missing directory for " + a);
            (a == "-p" ? db : root) = fs::absolute(argv[i]);
        } else if (a.starts_with('-')) throw std::runtime_error("unknown option " + a);
        else sources.insert(fs::weakly_canonical(fs::absolute(a)));
    }
    if (!fs::is_directory(root)) throw std::runtime_error("invalid project root " + root.string());
    vector<Input> inputs;
    if (!db.empty()) inputs = databaseInputs(db, sources);
    else for (auto& file : sources) inputs.push_back({file, fs::current_path(), {}});
    if (inputs.empty()) throw std::runtime_error("no C++ translation units; pass files or -p BUILD_DIR");
    root = fs::canonical(root);
    for (auto& dir : options.externalDirs) dir = fs::weakly_canonical(root / dir);
    bool anyUnderRoot = std::any_of(inputs.begin(), inputs.end(), [&](const auto& input) {
        return inProject(input.file, root, {});
    });
    std::erase_if(inputs, [&](const auto& input) { return !inProject(input.file, root, options.externalDirs); });
    if (inputs.empty()) {
        if (!anyUnderRoot) throw std::runtime_error("no project sources under " + root.string() + "; set --root to your source tree");
        std::cerr << "excheck: all project inputs are in excluded directories\n";
        return 0;
    }
    Checker checker(options);
    if (!indexProject(checker, inputs, flags, jobs)) return 2;
    bool hasErrors = false;
    for (const auto& d : checker.run()) {
        bool missingContract = d.code == "EX001";
        bool isError = !missingContract || options.warnings.missingContractIsError();
        hasErrors |= isError;
        printAt(d.at);
        std::cerr << (isError ? "error" : "warning") << ": [" << d.code << "] " << d.text;
        if (missingContract)
            std::cerr << (isError ? " [-Werror=missing-contract]" : " [-Wmissing-contract]");
        std::cerr << '\n';
        for (auto& note : d.trace) {
            printAt(note.at);
            std::cerr << "note: " << note.text << '\n';
        }
    }
    return hasErrors ? 1 : 0;
} catch (const std::exception& e) {
    std::cerr << "excheck: " << e.what() << '\n';
    return 2;
}
