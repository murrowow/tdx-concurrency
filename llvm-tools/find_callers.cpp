#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/InstrTypes.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/ModuleSlotTracker.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <cctype>
#include <fstream>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace llvm;

namespace {

cl::opt<std::string> CallerTargetsFile(
    "caller-targets-file",
    cl::desc("File containing functions whose callers should be found"),
    cl::init("temp"));
cl::opt<std::string> APIFunctionsFile(
    "api-functions-file",
    cl::desc("File containing API function names"),
    cl::init("api_calls"));

using ArgumentList = std::vector<std::string>;
using ArgumentOptions = std::set<std::optional<ArgumentList>>;
using FunctionPair = std::pair<std::string, std::string>;

struct CallTreeNode {
    ArgumentOptions Arguments;
    std::map<std::string, CallTreeNode> Children;
};

std::string normalizedFunctionName(StringRef Name) {
    size_t SuffixStart = Name.rfind('.');
    if (SuffixStart == StringRef::npos || SuffixStart + 1 == Name.size()) {
        return Name.str();
    }

    for (char Character : Name.drop_front(SuffixStart + 1)) {
        if (!std::isdigit(static_cast<unsigned char>(Character))) {
            return Name.str();
        }
    }
    return Name.take_front(SuffixStart).str();
}

std::set<std::string> readFunctionNames(StringRef Filename) {
    std::ifstream Input(Filename.str());
    if (!Input) {
        errs() << "Could not read function list " << Filename << '\n';
        report_fatal_error("Failed to load caller-analysis inputs");
    }

    std::set<std::string> Names;
    std::string Line;
    while (std::getline(Input, Line)) {
        StringRef Name = StringRef(Line).trim();
        if (!Name.empty()) {
            Names.insert(normalizedFunctionName(Name));
        }
    }
    if (Input.bad()) {
        errs() << "Error while reading function list " << Filename << '\n';
        report_fatal_error("Failed to load caller-analysis inputs");
    }
    return Names;
}

std::string formatArgument(const CallBase &Call, unsigned Index,
                           ModuleSlotTracker &SlotTracker) {
    const Value *Argument = Call.getArgOperand(Index);
    std::string Text;
    raw_string_ostream Output(Text);
    Argument->getType()->print(Output);

    std::string Attributes =
        Call.getAttributes().getParamAttrs(Index).getAsString();
    if (!Attributes.empty()) {
        Output << ' ' << Attributes;
    }
    Output << ' ';
    Argument->printAsOperand(Output, false, SlotTracker);
    return Output.str();
}

ArgumentList formatArguments(const CallBase &Call,
                             ModuleSlotTracker &SlotTracker) {
    ArgumentList Arguments;
    Arguments.reserve(Call.arg_size());
    for (unsigned Index = 0; Index < Call.arg_size(); ++Index) {
        Arguments.push_back(formatArgument(Call, Index, SlotTracker));
    }
    return Arguments;
}

std::string join(const std::vector<std::string> &Parts, StringRef Separator) {
    std::string Result;
    for (const std::string &Part : Parts) {
        if (!Result.empty()) {
            Result += Separator.str();
        }
        Result += Part;
    }
    return Result;
}

std::string formatCallArguments(const ArgumentOptions &Options) {
    std::vector<std::string> FormattedOptions;
    for (const std::optional<ArgumentList> &Arguments : Options) {
        FormattedOptions.push_back(
            Arguments ? join(*Arguments, ", ") : "arguments unavailable");
    }
    if (FormattedOptions.empty()) {
        return "(arguments unavailable)";
    }
    if (FormattedOptions.size() == 1) {
        return "(" + FormattedOptions.front() + ")";
    }

    std::vector<std::string> BracketedOptions;
    BracketedOptions.reserve(FormattedOptions.size());
    for (const std::string &Option : FormattedOptions) {
        BracketedOptions.push_back("[" + Option + "]");
    }
    return "(" + join(BracketedOptions, " | ") + ")";
}

void addCallPath(
    std::map<std::string, CallTreeNode> &CallTrees,
    const std::vector<const Function *> &Path,
    const std::map<FunctionPair, std::set<ArgumentList>> &ArgumentsByPair) {
    if (Path.size() < 2) {
        return;
    }

    std::string APIFunction = normalizedFunctionName(Path.front()->getName());
    CallTreeNode *Node = &CallTrees[APIFunction];
    for (size_t Index = 0; Index + 1 < Path.size(); ++Index) {
        std::string CallerName =
            normalizedFunctionName(Path[Index]->getName());
        std::string CalleeName =
            normalizedFunctionName(Path[Index + 1]->getName());
        CallTreeNode &Child = Node->Children[CalleeName];

        auto Arguments =
            ArgumentsByPair.find({CallerName, CalleeName});
        if (Arguments == ArgumentsByPair.end()) {
            Child.Arguments.insert(std::nullopt);
        } else {
            for (const ArgumentList &ArgumentList : Arguments->second) {
                Child.Arguments.insert(ArgumentList);
            }
        }
        Node = &Child;
    }
}

void printCallTree(
    const std::map<std::string, CallTreeNode> &Tree,
    std::vector<std::string> &Path) {
    for (const auto &[FunctionName, Node] : Tree) {
        std::string CallName = FunctionName;
        if (!Path.empty()) {
            CallName += formatCallArguments(Node.Arguments);
        }
        Path.push_back(std::move(CallName));

        if (Node.Children.empty()) {
            outs() << join(Path, " --> ") << '\n';
        } else {
            printCallTree(Node.Children, Path);
        }
        Path.pop_back();
    }
}

class FindCallersPass : public PassInfoMixin<FindCallersPass> {
public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        const std::set<std::string> Targets =
            readFunctionNames(CallerTargetsFile);
        const std::set<std::string> APIFunctions =
            readFunctionNames(APIFunctionsFile);

        std::map<const Function *, std::set<const Function *>> CallersByCallee;
        std::map<FunctionPair, std::set<ArgumentList>> ArgumentsByPair;
        ModuleSlotTracker SlotTracker(&M);
        for (Function &Caller : M) {
            if (Caller.isDeclaration()) {
                continue;
            }

            SlotTracker.incorporateFunction(Caller);
            for (Instruction &I : instructions(Caller)) {
                auto *Call = dyn_cast<CallBase>(&I);
                Function *Callee = Call ? Call->getCalledFunction() : nullptr;
                if (!Callee) {
                    continue;
                }

                std::string CallerName =
                    normalizedFunctionName(Caller.getName());
                std::string CalleeName =
                    normalizedFunctionName(Callee->getName());
                CallersByCallee[Callee].insert(&Caller);
                ArgumentsByPair[{CallerName, CalleeName}].insert(
                    formatArguments(*Call, SlotTracker));
            }
        }

        std::map<std::string, CallTreeNode> CallTrees;
        for (const std::string &Target : Targets) {
            for (Function &TargetFunction : M) {
                if (normalizedFunctionName(TargetFunction.getName()) != Target) {
                    continue;
                }

                struct SearchState {
                    const Function *Current;
                    std::vector<const Function *> Path;
                    std::set<const Function *> Visited;
                };
                std::vector<SearchState> Pending{
                    {&TargetFunction, {&TargetFunction}, {&TargetFunction}}};

                while (!Pending.empty()) {
                    SearchState State = std::move(Pending.back());
                    Pending.pop_back();
                    auto Callers = CallersByCallee.find(State.Current);
                    if (Callers == CallersByCallee.end()) {
                        continue;
                    }

                    for (const Function *Caller : Callers->second) {
                        if (State.Visited.find(Caller) != State.Visited.end()) {
                            continue;
                        }

                        std::string CallerName =
                            normalizedFunctionName(Caller->getName());
                        if (APIFunctions.find(CallerName) !=
                            APIFunctions.end()) {
                            std::vector<const Function *> CallPath{Caller};
                            CallPath.insert(CallPath.end(), State.Path.rbegin(),
                                            State.Path.rend());
                            addCallPath(CallTrees, CallPath, ArgumentsByPair);
                            continue;
                        }

                        SearchState Next = State;
                        Next.Current = Caller;
                        Next.Path.push_back(Caller);
                        Next.Visited.insert(Caller);
                        Pending.push_back(std::move(Next));
                    }
                }
            }
        }

        if (CallTrees.empty()) {
            outs() << "No API caller paths found\n";
            return PreservedAnalyses::all();
        }

        for (const auto &[APIFunction, Tree] : CallTrees) {
            outs() << APIFunction << ":\n";
            std::vector<std::string> Path{APIFunction};
            printCallTree(Tree.Children, Path);
        }
        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo() {
    return {
        LLVM_PLUGIN_API_VERSION,
        "FindCallers",
        LLVM_VERSION_STRING,
        [](PassBuilder &Builder) {
            Builder.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &Manager,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name != "find-api-callers") {
                        return false;
                    }
                    Manager.addPass(FindCallersPass());
                    return true;
                });
        }};
}
