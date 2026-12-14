/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include "Luau/Ast.h"
#include <functional>
#include <map>
#include <string>
#include <vector>
namespace waka::dialect {
struct Issue { std::string code, rule, message, note; Luau::Location location; };
struct Module { std::string path; Luau::AstStatBlock* root; bool packageMode = false; const std::string* source = nullptr; };
struct Result {
    std::vector<Issue> issues;
    std::string effects = "[]";
    std::string schemas = "[]";
    std::string metadata = "[]";
    std::string mappings = "[]";
    std::string fnhs = "[]";
};
using Resolver = std::function<std::string(const std::string&, const std::string&)>;
std::map<std::string, Result> analyze(const std::vector<Module>&, const Resolver&);
}
