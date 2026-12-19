#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/StringRef.h"
#include "llvm/IR/DebugInfoMetadata.h"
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
#include <set>
#include <string>
#include <tuple>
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
cl::opt<std::string> SourceArgumentsFile(
    "source-call-arguments-file",
    cl::desc("TSV file mapping source locations to source call arguments"),
    cl::init(""));

using ArgumentList = std::vector<std::string>;
using FunctionPair = std::pair<std::string, std::string>;
using SourceCallKey =
    std::tuple<std::string, unsigned, unsigned, std::string>;
using SourceCallLineKey = std::tuple<std::string, unsigned, std::string>;

struct SourceCallArguments {
    std::map<SourceCallKey, std::set<ArgumentList>> ByLocation;
    std::map<SourceCallLineKey, std::set<ArgumentList>> ByLine;
};

using LockCallSummary =
    std::tuple<bool, std::string, ArgumentList, std::string, ArgumentList>;
using LockCallSummaries = std::set<LockCallSummary>;

std::string normalizeSourcePath(StringRef Path) {
    std::string Normalized = Path.str();
    std::replace(Normalized.begin(), Normalized.end(), '\\', '/');
    for (StringRef Marker : {"/src/", "/include/", "/libs/"}) {
        size_t MarkerPosition = Normalized.find(Marker.str());
        if (MarkerPosition != std::string::npos) {
            return Normalized.substr(MarkerPosition + 1);
        }
    }
    return Normalized;
}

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

SourceCallArguments readSourceCallArguments(StringRef Filename) {
    SourceCallArguments ArgumentsByLocation;
    if (Filename.empty()) {
        return ArgumentsByLocation;
    }

    std::ifstream Input(Filename.str());
    if (!Input) {
        errs() << "Could not read source call arguments " << Filename << '\n';
        report_fatal_error("Failed to load source call arguments");
    }

    std::string Line;
    while (std::getline(Input, Line)) {
        std::vector<std::string> Fields;
        size_t Start = 0;
        while (true) {
            size_t Separator = Line.find('\t', Start);
            Fields.push_back(Line.substr(
                Start, Separator == std::string::npos
                           ? std::string::npos
                           : Separator - Start));
            if (Separator == std::string::npos) {
                break;
            }
            Start = Separator + 1;
        }

        unsigned LineNumber = 0;
        unsigned Column = 0;
        if (Fields.size() < 5 ||
            StringRef(Fields[1]).getAsInteger(10, LineNumber) ||
            StringRef(Fields[2]).getAsInteger(10, Column)) {
            errs() << "Invalid source call argument record: " << Line << '\n';
            report_fatal_error("Failed to parse source call arguments");
        }

        ArgumentList SourceArguments(Fields.begin() + 5, Fields.end());
        std::string Path = normalizeSourcePath(Fields[0]);
        std::string Callee = normalizedFunctionName(Fields[3]);
        ArgumentsByLocation.ByLocation[
            {Path, LineNumber, Column, Callee}]
            .insert(SourceArguments);
        ArgumentsByLocation.ByLine[{Path, LineNumber, Callee}].insert(
            std::move(SourceArguments));
    }
    if (Input.bad()) {
        errs() << "Error while reading source call arguments " << Filename
               << '\n';
        report_fatal_error("Failed to load source call arguments");
    }
    return ArgumentsByLocation;
}

std::string sourcePath(const DIFile &File) {
    StringRef Filename = File.getFilename();
    StringRef Directory = File.getDirectory();
    std::string Path;
    if (!Filename.empty() && Filename.front() == '/') {
        Path = Filename.str();
    } else if (Directory.empty()) {
        Path = Filename.str();
    } else {
        Path = Directory.str() + "/" + Filename.str();
    }
    return normalizeSourcePath(Path);
}

const ArgumentList *findSourceArguments(
    const CallBase &Call, const Function &Callee,
    const SourceCallArguments &ArgumentsByLocation) {
    DebugLoc Location = Call.getDebugLoc();
    if (!Location || !Location->getScope() ||
        !Location->getScope()->getFile()) {
        return nullptr;
    }

    const std::string Path = sourcePath(*Location->getScope()->getFile());
    const std::string CalleeName = normalizedFunctionName(Callee.getName());
    auto findUniqueMatchingArguments =
        [&Call](const std::set<ArgumentList> &Candidates)
        -> const ArgumentList * {
        const ArgumentList *Match = nullptr;
        for (const ArgumentList &Candidate : Candidates) {
            if (Candidate.size() != Call.arg_size()) {
                continue;
            }
            if (Match) {
                return nullptr;
            }
            Match = &Candidate;
        }
        return Match;
    };

    auto Exact = ArgumentsByLocation.ByLocation.find(
        {Path, Location->getLine(), Location->getColumn(), CalleeName});
    if (Exact != ArgumentsByLocation.ByLocation.end()) {
        return findUniqueMatchingArguments(Exact->second);
    }

    auto ByLine = ArgumentsByLocation.ByLine.find(
        {Path, Location->getLine(), CalleeName});
    if (ByLine == ArgumentsByLocation.ByLine.end()) {
        return nullptr;
    }
    return findUniqueMatchingArguments(ByLine->second);
}

std::string formatArgument(const CallBase &Call, const Function &Callee,
                           unsigned Index, ModuleSlotTracker &SlotTracker,
                           const ArgumentList *SourceArguments) {
    const Value *ActualArgument = Call.getArgOperand(Index);
    const Argument *FormalArgument =
        Index < Callee.arg_size() ? Callee.getArg(Index) : nullptr;
    std::string Text;
    raw_string_ostream Output(Text);

    std::string Attributes =
        Call.getAttributes().getParamAttrs(Index).getAsString();
    if (FormalArgument) {
        if (FormalArgument->hasName()) {
            Output << FormalArgument->getName();
        } else {
            Output << "arg" << Index;
        }
        Output << ": ";
        FormalArgument->getType()->print(Output);
        Output << " <- ";
    } else {
        Output << "vararg" << Index - Callee.arg_size() << ": ";
        ActualArgument->getType()->print(Output);
        Output << " <- ";
    }
    if (!Attributes.empty()) {
        Output << Attributes << ' ';
    }
    ActualArgument->printAsOperand(Output, false, SlotTracker);
    if (SourceArguments) {
        Output << " [source: " << (*SourceArguments)[Index] << ']';
    }
    return Output.str();
}

ArgumentList formatArguments(const CallBase &Call,
                             const Function &Callee,
                             ModuleSlotTracker &SlotTracker,
                             const SourceCallArguments &SourceArgumentsByLocation) {
    ArgumentList Arguments;
    Arguments.reserve(Call.arg_size());
    const ArgumentList *SourceArguments =
        findSourceArguments(Call, Callee, SourceArgumentsByLocation);
    for (unsigned Index = 0; Index < Call.arg_size(); ++Index) {
        Arguments.push_back(formatArgument(Call, Callee, Index, SlotTracker,
                                            SourceArguments));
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

void addCallSummary(
    std::map<std::string, LockCallSummaries> &SummariesByAPI,
    const std::vector<const Function *> &Path,
    const std::map<FunctionPair, std::set<ArgumentList>> &ArgumentsByPair) {
    if (Path.size() < 2) {
        return;
    }

    std::string APIFunction = normalizedFunctionName(Path.front()->getName());
    std::string LockFunction = normalizedFunctionName(Path.back()->getName());
    std::string LockCaller =
        normalizedFunctionName(Path[Path.size() - 2]->getName());
    const std::set<ArgumentList> &LockArguments =
        ArgumentsByPair.at({LockCaller, LockFunction});

    LockCallSummaries &Summaries = SummariesByAPI[APIFunction];
    if (Path.size() == 2) {
        for (const ArgumentList &Arguments : LockArguments) {
            Summaries.emplace(true, "", ArgumentList{}, LockFunction,
                              Arguments);
        }
        return;
    }

    std::string EntryFunction = normalizedFunctionName(Path[1]->getName());
    const std::set<ArgumentList> &EntryArguments =
        ArgumentsByPair.at({APIFunction, EntryFunction});
    for (const ArgumentList &EntryCallArguments : EntryArguments) {
        for (const ArgumentList &LockCallArguments : LockArguments) {
            Summaries.emplace(false, EntryFunction, EntryCallArguments,
                              LockFunction, LockCallArguments);
        }
    }
}

class FindCallersPass : public PassInfoMixin<FindCallersPass> {
public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        const std::set<std::string> Targets =
            readFunctionNames(CallerTargetsFile);
        const std::set<std::string> APIFunctions =
            readFunctionNames(APIFunctionsFile);
        const SourceCallArguments SourceArgumentsByLocation =
            readSourceCallArguments(SourceArgumentsFile);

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
                    formatArguments(*Call, *Callee, SlotTracker,
                                    SourceArgumentsByLocation));
            }
        }

        std::map<std::string, LockCallSummaries> SummariesByAPI;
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
                            addCallSummary(SummariesByAPI, CallPath,
                                           ArgumentsByPair);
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

        if (SummariesByAPI.empty()) {
            outs() << "No API caller paths found\n";
            return PreservedAnalyses::all();
        }

        for (const auto &[APIFunction, Summaries] : SummariesByAPI) {
            outs() << APIFunction << ":\n";
            for (const auto &[DirectLockCall, EntryFunction, EntryArguments,
                              LockFunction, LockArguments] : Summaries) {
                outs() << APIFunction << " -> ";
                if (!DirectLockCall) {
                    outs() << EntryFunction << '('
                           << join(EntryArguments, ", ") << ") -> ";
                }
                outs() << LockFunction << '('
                       << join(LockArguments, ", ") << ")\n";
            }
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
