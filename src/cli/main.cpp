// branchdb — console front end.
//
//   branchdb <dir>                 open the database (create it if missing) and start the REPL
//   branchdb <dir> --create        same, but fail if the database already exists
//   branchdb <dir> -c "stmt; ..."  run statements and exit
//   branchdb <dir> -f script.sql   run a script and exit
//   --echo                         print every statement before its result (for -c / -f)
//
// Exit code: 0 on success, 1 if any statement failed in -c/-f mode, 2 on usage errors.

#include <fstream>
#include <iostream>
#include <sstream>
#include <string>

#include <unistd.h>

#include "common/error.h"
#include "sql/executor.h"
#include "sql/parser.h"
#include "version/database.h"

using namespace branchdb;

namespace {

int usage() {
    std::cerr << "usage: branchdb <directory> [--create] [--echo] [-c \"statements\" | -f script.sql]\n";
    return 2;
}

// Runs one statement and prints its result. Returns false on error.
bool runStatement(sql::Executor& executor, const std::string& text) {
    try {
        sql::ResultSet result = executor.execute(text);
        std::cout << sql::formatTable(result);
        if (!result.message.empty()) std::cout << result.message << "\n";
        return true;
    } catch (const Error& e) {
        std::cout << "error: " << e.what() << "\n";
        return false;
    }
}

std::string trimmed(const std::string& s) {
    const size_t first = s.find_first_not_of(" \t\r\n");
    const size_t last = s.find_last_not_of(" \t\r\n");
    return first == std::string::npos ? std::string() : s.substr(first, last - first + 1);
}

// Batch mode stops at the first failing statement.
bool runScript(sql::Executor& executor, const std::string& script, bool echo) {
    std::string rest;
    std::vector<std::string> statements = sql::splitStatements(script, &rest);
    if (!rest.empty()) statements.push_back(rest);
    for (const std::string& s : statements) {
        if (echo) std::cout << "\nbranchdb> " << trimmed(s) << ";\n";
        if (!runStatement(executor, s)) return false;
    }
    return true;
}

void repl(sql::Executor& executor) {
    const bool interactive = ::isatty(STDIN_FILENO);
    std::string pending, line;
    for (;;) {
        if (interactive) std::cout << (pending.empty() ? "branchdb> " : "       -> ") << std::flush;
        if (!std::getline(std::cin, line)) break;
        if (pending.empty() && (line == "exit" || line == "quit" || line == "\\q")) break;
        pending += line;
        pending += '\n';
        std::string rest;
        for (const std::string& s : sql::splitStatements(pending, &rest)) runStatement(executor, s);
        pending = rest;
    }
}

} // namespace

int main(int argc, char** argv) {
    std::string directory, command, scriptPath;
    bool create = false, echo = false;
    for (int i = 1; i < argc; ++i) {
        std::string arg = argv[i];
        if (arg == "--create") {
            create = true;
        } else if (arg == "--echo") {
            echo = true;
        } else if (arg == "-c" && i + 1 < argc) {
            command = argv[++i];
        } else if (arg == "-f" && i + 1 < argc) {
            scriptPath = argv[++i];
        } else if (!arg.empty() && arg[0] != '-' && directory.empty()) {
            directory = arg;
        } else {
            return usage();
        }
    }
    if (directory.empty()) return usage();

    try {
        std::unique_ptr<Database> db;
        if (create || !Database::exists(directory)) {
            db = Database::create(directory);
            std::cerr << "Created a new database in '" << directory << "'\n";
        } else {
            db = Database::open(directory);
        }
        sql::Executor executor(*db);

        if (!scriptPath.empty()) {
            std::ifstream in(scriptPath);
            if (!in) {
                std::cerr << "error: cannot open script '" << scriptPath << "'\n";
                return 1;
            }
            std::stringstream buffer;
            buffer << in.rdbuf();
            return runScript(executor, buffer.str(), echo) ? 0 : 1;
        }
        if (!command.empty()) return runScript(executor, command, echo) ? 0 : 1;

        repl(executor);
        if (db->isMerging()) std::cerr << "note: the unfinished merge was aborted\n";
        else if (db->hasChanges()) std::cerr << "note: uncommitted changes were discarded\n";
        return 0;
    } catch (const Error& e) {
        std::cerr << "error: " << e.what() << "\n";
        return 1;
    }
}
