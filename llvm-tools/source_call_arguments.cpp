#include "clang/AST/ASTContext.h"
#include "clang/AST/Expr.h"
#include "clang/AST/ASTTypeTraits.h"
#include "clang/AST/Decl.h"
#include "clang/ASTMatchers/ASTMatchFinder.h"
#include "clang/Lex/Lexer.h"
#include "clang/Tooling/CommonOptionsParser.h"
#include "clang/Tooling/Tooling.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/raw_ostream.h"

#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace clang;
using namespace clang::ast_matchers;
using namespace clang::tooling;

namespace {

llvm::cl::OptionCategory Category("source-call-arguments");
llvm::cl::opt<std::string> APIFunctionsFile(
    "api-functions-file",
    llvm::cl::desc("File containing high-level API function names"),
    llvm::cl::init(""), llvm::cl::cat(Category));
llvm::cl::opt<std::string> LockAccessSummaryFile(
    "lock-access-summary-file",
    llvm::cl::desc("Output file for per-API lock access summaries"),
    llvm::cl::init(""), llvm::cl::cat(Category));
llvm::cl::opt<std::string> VariableAccessesFile(
    "variable-accesses-file",
    llvm::cl::desc("Output TSV file for source-level variable accesses"),
    llvm::cl::init(""), llvm::cl::cat(Category));

struct CallEdge {
    std::string CallerKey;
    std::string CallerName;
    std::string CalleeKey;
    std::string CalleeName;
    std::string File;
    unsigned Line = 0;
    unsigned Column = 0;
    std::vector<std::string> Arguments;
    std::vector<unsigned> PointerArgumentIndexes;
    bool IsLockHeaderFunction = false;

    bool operator<(const CallEdge &Other) const {
        return std::tie(CallerKey, CalleeKey, File, Line, Column, CalleeName,
                        Arguments, PointerArgumentIndexes,
                        IsLockHeaderFunction) <
               std::tie(Other.CallerKey, Other.CalleeKey, Other.File,
                        Other.Line, Other.Column, Other.CalleeName,
                        Other.Arguments, Other.PointerArgumentIndexes,
                        Other.IsLockHeaderFunction);
    }
};

std::string normalizeSourcePath(llvm::StringRef Path) {
    std::string Normalized = Path.str();
    for (char &Character : Normalized) {
        if (Character == '\\') {
            Character = '/';
        }
    }
    for (llvm::StringRef Marker : {"/src/", "/include/", "/libs/"}) {
        size_t MarkerPosition = Normalized.find(Marker.str());
        if (MarkerPosition != std::string::npos) {
            return Normalized.substr(MarkerPosition + 1);
        }
    }
    return Normalized;
}

const FunctionDecl *findEnclosingFunction(const CallExpr &Call,
                                          ASTContext &Context) {
    DynTypedNode Node = DynTypedNode::create(Call);
    for (unsigned Depth = 0; Depth < 64; ++Depth) {
        DynTypedNodeList Parents = Context.getParents(Node);
        if (Parents.empty()) {
            return nullptr;
        }
        if (const auto *Function = Parents[0].get<FunctionDecl>()) {
            return Function;
        }
        Node = Parents[0];
    }
    return nullptr;
}

std::string functionKey(const FunctionDecl &Function,
                        const SourceManager &SourceManager) {
    const FunctionDecl *Definition = Function.getDefinition();
    const FunctionDecl &CanonicalFunction = Definition ? *Definition : Function;
    std::string Name = CanonicalFunction.getNameAsString();
    if (CanonicalFunction.getStorageClass() != SC_Static) {
        return Name;
    }

    SourceLocation Location =
        SourceManager.getExpansionLoc(CanonicalFunction.getLocation());
    return normalizeSourcePath(SourceManager.getFilename(Location)) + "::" +
           Name;
}

bool isLockHeaderFunction(const FunctionDecl &Function,
                          const SourceManager &SourceManager) {
    const FunctionDecl *Definition = Function.getDefinition();
    SourceLocation Location = SourceManager.getExpansionLoc(
        Definition ? Definition->getLocation() : Function.getLocation());
    llvm::StringRef Filename = SourceManager.getFilename(Location);
    size_t Slash = Filename.rfind('/');
    return Filename.drop_front(Slash == llvm::StringRef::npos ? 0 : Slash + 1)
        .equals("tdx_locks.h");
}

std::string singleLine(llvm::StringRef Text) {
    std::string Result;
    Result.reserve(Text.size());
    bool PreviousWasSpace = false;
    for (char Character : Text) {
        if (Character == '\n' || Character == '\r' || Character == '\t') {
            Character = ' ';
        }
        if (Character == ' ' && PreviousWasSpace) {
            continue;
        }
        Result.push_back(Character);
        PreviousWasSpace = Character == ' ';
    }
    return Result;
}

class VariableAccessCollector : public MatchFinder::MatchCallback {
    void addAccess(const Expr &Expression, llvm::StringRef Mode,
                   const MatchFinder::MatchResult &Result) {
        if (!Result.SourceManager || !Result.Context) {
            return;
        }

        const SourceManager &SourceManager = *Result.SourceManager;
        SourceLocation Location =
            SourceManager.getExpansionLoc(Expression.getExprLoc());
        if (Location.isInvalid() || SourceManager.isInSystemHeader(Location)) {
            return;
        }

        PresumedLoc Presumed = SourceManager.getPresumedLoc(Location);
        if (Presumed.isInvalid()) {
            return;
        }

        bool Invalid = false;
        llvm::StringRef Text = Lexer::getSourceText(
            CharSourceRange::getTokenRange(Expression.getSourceRange()),
            SourceManager, Result.Context->getLangOpts(), &Invalid);

        std::string Record = normalizeSourcePath(Presumed.getFilename());
        Record += '\t' + std::to_string(Presumed.getLine());
        Record += '\t' + std::to_string(Presumed.getColumn());
        Record += '\t' + Mode.str();
        Record += '\t' + (Invalid || Text.empty()
                              ? std::string("<source unavailable>")
                              : singleLine(Text));
        Accesses.insert(std::move(Record));
    }

public:
    void run(const MatchFinder::MatchResult &Result) override {
        if (const auto *Read =
                Result.Nodes.getNodeAs<ImplicitCastExpr>("read")) {
            addAccess(*Read->getSubExpr(), "R", Result);
        }
        if (const auto *Assignment =
                Result.Nodes.getNodeAs<BinaryOperator>("assignment")) {
            addAccess(*Assignment->getLHS(),
                      Assignment->isCompoundAssignmentOp() ? "R/W" : "W",
                      Result);
        }
        if (const auto *Update =
                Result.Nodes.getNodeAs<UnaryOperator>("update")) {
            addAccess(*Update->getSubExpr(), "R/W", Result);
        }
    }

    bool write(llvm::StringRef Filename) const {
        std::ofstream Output(Filename.str());
        if (!Output) {
            llvm::errs() << "Could not write variable accesses " << Filename
                         << '\n';
            return false;
        }
        for (const std::string &Access : Accesses) {
            Output << Access << '\n';
        }
        Output.flush();
        if (!Output) {
            llvm::errs() << "Error while writing variable accesses " << Filename
                         << '\n';
            return false;
        }
        return true;
    }

private:
    std::set<std::string> Accesses;
};

class CallArgumentCollector : public MatchFinder::MatchCallback {
public:
    void run(const MatchFinder::MatchResult &Result) override {
        const auto *Call = Result.Nodes.getNodeAs<CallExpr>("call");
        if (!Call || !Result.SourceManager || !Result.Context) {
            return;
        }

        const FunctionDecl *Callee = Call->getDirectCallee();
        if (!Callee) {
            return;
        }

        const SourceManager &SourceManager = *Result.SourceManager;
        SourceLocation Location =
            SourceManager.getExpansionLoc(Call->getExprLoc());
        if (Location.isInvalid() || SourceManager.isInSystemHeader(Location)) {
            return;
        }

        PresumedLoc Presumed = SourceManager.getPresumedLoc(Location);
        if (Presumed.isInvalid()) {
            return;
        }

        std::string Record = singleLine(Presumed.getFilename());
        Record += '\t' + std::to_string(Presumed.getLine());
        Record += '\t' + std::to_string(Presumed.getColumn());
        Record += '\t' + Callee->getNameAsString();
        bool IsStaticInline =
            Callee->getStorageClass() == SC_Static &&
            Callee->isInlineSpecified();
        Record += '\t' + std::string(IsStaticInline ? "1" : "0");
        for (const Expr *Argument : Call->arguments()) {
            bool Invalid = false;
            llvm::StringRef Text = Lexer::getSourceText(
                CharSourceRange::getTokenRange(Argument->getSourceRange()),
                SourceManager, Result.Context->getLangOpts(), &Invalid);
            Record += '\t';
            Record += Invalid || Text.empty()
                          ? "<source unavailable>"
                          : singleLine(Text);
        }
        Records.insert(std::move(Record));

        const FunctionDecl *Caller =
            findEnclosingFunction(*Call, *Result.Context);
        if (!Caller) {
            return;
        }

        CallEdge Edge;
        Edge.CallerKey = functionKey(*Caller, SourceManager);
        Edge.CallerName = Caller->getNameAsString();
        Edge.CalleeKey = functionKey(*Callee, SourceManager);
        Edge.CalleeName = Callee->getNameAsString();
        Edge.File = normalizeSourcePath(Presumed.getFilename());
        Edge.Line = Presumed.getLine();
        Edge.Column = Presumed.getColumn();
        Edge.IsLockHeaderFunction = isLockHeaderFunction(*Callee, SourceManager);
        for (unsigned Index = 0; Index < Callee->getNumParams() &&
                                 Index < Call->getNumArgs();
             ++Index) {
            if (Callee->getParamDecl(Index)->getType()->isPointerType()) {
                Edge.PointerArgumentIndexes.push_back(Index);
            }
        }
        for (const Expr *Argument : Call->arguments()) {
            bool Invalid = false;
            llvm::StringRef Text = Lexer::getSourceText(
                CharSourceRange::getTokenRange(Argument->getSourceRange()),
                SourceManager, Result.Context->getLangOpts(), &Invalid);
            Edge.Arguments.push_back(
                Invalid || Text.empty() ? "<source unavailable>"
                                        : singleLine(Text));
        }
        CallEdges.insert(std::move(Edge));
    }

    void print() const {
        for (const std::string &Record : Records) {
            llvm::outs() << Record << '\n';
        }
    }

    bool writeLockAccessSummary(llvm::StringRef APIFile,
                               llvm::StringRef OutputFile) const {
        if (APIFile.empty()) {
            llvm::errs() << "An API function list is required to generate "
                            "the lock access summary\n";
            return false;
        }

        std::ifstream APIInput(APIFile.str());
        if (!APIInput) {
            llvm::errs() << "Could not read API function list " << APIFile
                         << '\n';
            return false;
        }

        std::set<std::string> APIFunctions;
        std::string Line;
        while (std::getline(APIInput, Line)) {
            llvm::StringRef Name(Line);
            Name = Name.trim();
            if (!Name.empty()) {
                APIFunctions.insert(Name.str());
            }
        }
        if (APIInput.bad()) {
            llvm::errs() << "Error while reading API function list " << APIFile
                         << '\n';
            return false;
        }

        std::ofstream Output(OutputFile.str());
        if (!Output) {
            llvm::errs() << "Could not write lock access summary "
                         << OutputFile << '\n';
            return false;
        }

        std::map<std::string, std::vector<const CallEdge *>> CallsByCaller;
        for (const CallEdge &Edge : CallEdges) {
            CallsByCaller[Edge.CallerKey].push_back(&Edge);
        }

        for (const std::string &APIFunction : APIFunctions) {
            Output << APIFunction << ":\n";
            struct SearchState {
                std::string FunctionKey;
                const CallEdge *APICall;
            };
            std::vector<SearchState> Pending{{APIFunction, nullptr}};
            std::set<std::tuple<std::string, std::string, unsigned, unsigned,
                                std::string>>
                Visited;
            std::set<std::tuple<std::string, std::string, std::string,
                                std::string, std::string, unsigned,
                                std::string, std::string, unsigned, unsigned>>
                Effects;

            while (!Pending.empty()) {
                SearchState State = std::move(Pending.back());
                Pending.pop_back();
                const std::string TriggerFile =
                    State.APICall ? State.APICall->File : "";
                const unsigned TriggerLine =
                    State.APICall ? State.APICall->Line : 0;
                const unsigned TriggerColumn =
                    State.APICall ? State.APICall->Column : 0;
                const std::string TriggerCallee =
                    State.APICall ? State.APICall->CalleeName : "";
                if (!Visited
                         .emplace(State.FunctionKey, TriggerFile, TriggerLine,
                                  TriggerColumn, TriggerCallee)
                         .second) {
                    continue;
                }

                auto Calls = CallsByCaller.find(State.FunctionKey);
                if (Calls == CallsByCaller.end()) {
                    continue;
                }
                for (const CallEdge *Edge : Calls->second) {
                    if (Edge->IsLockHeaderFunction) {
                        const std::string Mode =
                            Edge->CalleeName == "is_lock_hp_set"
                                ? "R"
                                : "R/W";
                        const CallEdge *APICall =
                            State.APICall ? State.APICall : Edge;
                        for (unsigned Index : Edge->PointerArgumentIndexes) {
                            std::string Argument =
                                Index < Edge->Arguments.size()
                                    ? Edge->Arguments[Index]
                                    : "<source unavailable>";
                            Effects.emplace(Mode, std::move(Argument),
                                            Edge->CalleeName,
                                            Edge->CallerName, Edge->File,
                                            Edge->Line, APICall->CalleeName,
                                            APICall->File, APICall->Line,
                                            APICall->Column);
                        }
                    } else {
                        const CallEdge *APICall =
                            State.APICall ? State.APICall : Edge;
                        Pending.push_back({Edge->CalleeKey, APICall});
                    }
                }
            }

            if (Effects.empty()) {
                Output << "  (no reachable tdx_locks.h calls)\n";
                continue;
            }
            for (const auto &[Mode, Argument, Callee, Caller, File,
                              LineNumber, APICallee, APIFile, APILine,
                              APIColumn] : Effects) {
                Output << "  " << Mode << ' ' << Argument << " via " << Callee
                       << " (in " << Caller << " at " << File << ':'
                       << LineNumber << ") [cfg-call: " << APICallee << '@'
                       << APIFile << ':' << APILine << ':' << APIColumn
                       << "]\n";
            }
        }

        Output.flush();
        if (!Output) {
            llvm::errs() << "Error while writing lock access summary "
                         << OutputFile << '\n';
            return false;
        }
        return true;
    }

private:
    std::set<std::string> Records;
    std::set<CallEdge> CallEdges;
};

} // namespace

int main(int argc, const char **argv) {
    auto Parser =
        CommonOptionsParser::create(argc, argv, Category, llvm::cl::OneOrMore);
    if (!Parser) {
        llvm::errs() << llvm::toString(Parser.takeError()) << '\n';
        return 1;
    }

    ClangTool Tool(Parser->getCompilations(), Parser->getSourcePathList());
    CallArgumentCollector Collector;
    MatchFinder Finder;
    Finder.addMatcher(callExpr(callee(functionDecl())).bind("call"),
                      &Collector);
    VariableAccessCollector VariableAccesses;
    Finder.addMatcher(
        implicitCastExpr(hasCastKind(CK_LValueToRValue)).bind("read"),
        &VariableAccesses);
    Finder.addMatcher(binaryOperator(isAssignmentOperator()).bind("assignment"),
                      &VariableAccesses);
    Finder.addMatcher(
        unaryOperator(anyOf(hasOperatorName("++"), hasOperatorName("--")))
            .bind("update"),
        &VariableAccesses);

    int Result = Tool.run(newFrontendActionFactory(&Finder).get());
    if (Result != 0) {
        return Result;
    }
    if (!LockAccessSummaryFile.empty() &&
        !Collector.writeLockAccessSummary(APIFunctionsFile,
                                          LockAccessSummaryFile)) {
        return 1;
    }
    if (!VariableAccessesFile.empty() &&
        !VariableAccesses.write(VariableAccessesFile)) {
        return 1;
    }
    Collector.print();
    return 0;
}
