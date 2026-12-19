#include "llvm/ADT/ArrayRef.h"
#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PassManager.h"
#include "llvm/Passes/PassBuilder.h"
#if __has_include("llvm/Plugins/PassPlugin.h")
#include "llvm/Plugins/PassPlugin.h"
#else
#include "llvm/Passes/PassPlugin.h"
#endif
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/ErrorHandling.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Path.h"
#include "llvm/Support/Program.h"
#include "llvm/Support/raw_ostream.h"

#include <algorithm>
#include <fstream>
#include <map>
#include <set>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

using namespace llvm;

namespace {

cl::opt<std::string> CFGOutputDirectory(
    "cfg-output-dir", cl::desc("Directory for annotated CFG .dot and .svg files"),
    cl::init("."));
cl::opt<std::string> CFGDotProgram(
    "cfg-dot-program", cl::desc("Graphviz dot executable"), cl::init("dot"));
cl::opt<std::string> LockAccessSummaryFile(
    "lock-access-summary-file",
    cl::desc("Summary file containing API lock access effects"),
    cl::init(""));
cl::opt<std::string> SourceCallArgumentsFile(
    "source-call-arguments-file",
    cl::desc("TSV file mapping source call locations to argument expressions"),
    cl::init(""));
cl::opt<std::string> VariableAccessesFile(
    "variable-accesses-file",
    cl::desc("TSV file mapping source lines to variable reads and writes"),
    cl::init(""));

constexpr StringLiteral SourceMetadataKind = "cfg.source";
using CFGCallKey =
    std::tuple<std::string, std::string, unsigned, unsigned, std::string>;
using CFGLineKey =
    std::tuple<std::string, std::string, unsigned, std::string>;
using SourceArgumentList = std::vector<std::string>;
using SourceCallKey =
    std::tuple<std::string, unsigned, unsigned, std::string>;
using SourceCallLineKey = std::tuple<std::string, unsigned, std::string>;
using VariableAccessLineKey = std::tuple<std::string, unsigned>;

struct CFGAccessSummaries {
    std::map<CFGCallKey, std::set<std::string>> ByLocation;
    std::map<CFGLineKey, std::map<unsigned, std::set<std::string>>> ByLine;
};

struct CFGSourceArguments {
    std::map<SourceCallKey, std::set<SourceArgumentList>> ByLocation;
    std::map<SourceCallLineKey, std::set<SourceArgumentList>> ByLine;
    std::map<SourceCallLineKey, std::set<SourceArgumentList>>
        StaticInlineByLine;
};

struct CFGVariableAccesses {
    std::map<VariableAccessLineKey, std::set<std::string>> ByLine;
};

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

std::string normalizedFunctionName(StringRef Name) {
    size_t SuffixStart = Name.rfind('.');
    if (SuffixStart == StringRef::npos || SuffixStart + 1 == Name.size()) {
        return Name.str();
    }
    for (char Character : Name.drop_front(SuffixStart + 1)) {
        if (Character < '0' || Character > '9') {
            return Name.str();
        }
    }
    return Name.take_front(SuffixStart).str();
}

CFGAccessSummaries readCFGAccessSummaries(StringRef Filename) {
    CFGAccessSummaries Summaries;
    if (Filename.empty()) {
        return Summaries;
    }

    std::ifstream Input(Filename.str());
    if (!Input) {
        errs() << "Could not read lock access summary " << Filename << '\n';
        report_fatal_error("Failed to load CFG lock access summaries");
    }

    std::string CurrentAPI;
    std::string Line;
    while (std::getline(Input, Line)) {
        StringRef Record(Line);
        StringRef Trimmed = Record.trim();
        if (Trimmed.empty()) {
            continue;
        }
        if (!Record.empty() && Record.front() != ' ' &&
            Trimmed.back() == ':') {
            CurrentAPI = Trimmed.drop_back().str();
            continue;
        }

        constexpr StringLiteral TriggerMarker = " [cfg-call: ";
        size_t TriggerPosition = Record.rfind(TriggerMarker);
        if (TriggerPosition == StringRef::npos) {
            if (Record.find(" via ") != StringRef::npos) {
                errs() << "Lock summary entry is missing its CFG call site: "
                       << Line << '\n';
                report_fatal_error("Malformed CFG lock access summary");
            }
            continue;
        }
        if (CurrentAPI.empty()) {
            errs() << "Lock summary entry appears before an API heading: "
                   << Line << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }

        StringRef Effect = Record.take_front(TriggerPosition).trim();
        size_t ViaPosition = Effect.find(" via ");
        if (ViaPosition == StringRef::npos) {
            errs() << "Malformed lock effect in summary: " << Line << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }
        Effect = Effect.take_front(ViaPosition).trim();
        size_t ModeSeparator = Effect.find(' ');
        if (ModeSeparator == StringRef::npos) {
            errs() << "Malformed lock effect mode in summary: " << Line
                   << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }
        StringRef Mode = Effect.take_front(ModeSeparator);
        StringRef Expression = Effect.drop_front(ModeSeparator + 1).trim();
        if ((Mode != "R" && Mode != "W" && Mode != "R/W") ||
            Expression.empty()) {
            errs() << "Invalid lock effect in summary: " << Line << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }

        StringRef Trigger = Record.drop_front(TriggerPosition +
                                               TriggerMarker.size());
        if (Trigger.empty() || Trigger.back() != ']') {
            errs() << "Malformed CFG call location in summary: " << Line
                   << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }
        Trigger = Trigger.drop_back();
        size_t AtPosition = Trigger.find('@');
        if (AtPosition == StringRef::npos) {
            errs() << "Malformed CFG call target in summary: " << Line << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }

        StringRef Callee = Trigger.take_front(AtPosition);
        StringRef Location = Trigger.drop_front(AtPosition + 1);
        size_t ColumnSeparator = Location.rfind(':');
        size_t LineSeparator =
            ColumnSeparator == StringRef::npos
                ? StringRef::npos
                : Location.take_front(ColumnSeparator).rfind(':');
        unsigned LineNumber = 0;
        unsigned Column = 0;
        if (Callee.empty() || LineSeparator == StringRef::npos ||
            Location.drop_front(ColumnSeparator + 1)
                .getAsInteger(10, Column) ||
            Location.slice(LineSeparator + 1, ColumnSeparator)
                .getAsInteger(10, LineNumber)) {
            errs() << "Invalid CFG call location in summary: " << Line << '\n';
            report_fatal_error("Malformed CFG lock access summary");
        }

        std::string Path = normalizeSourcePath(
            Location.take_front(LineSeparator));
        std::string CalleeName = normalizedFunctionName(Callee);
        std::string EffectText = "(";
        EffectText += Mode.str();
        EffectText += ", ";
        EffectText += Expression.str();
        EffectText += ")";
        Summaries.ByLocation[{CurrentAPI, Path, LineNumber, Column,
                              CalleeName}]
            .insert(EffectText);
        Summaries.ByLine[{CurrentAPI, Path, LineNumber, CalleeName}][Column]
            .insert(std::move(EffectText));
    }
    if (Input.bad()) {
        errs() << "Error while reading lock access summary " << Filename
               << '\n';
        report_fatal_error("Failed to load CFG lock access summaries");
    }
    return Summaries;
}

CFGSourceArguments readCFGSourceArguments(StringRef Filename) {
    CFGSourceArguments ArgumentsByLocation;
    if (Filename.empty()) {
        return ArgumentsByLocation;
    }

    std::ifstream Input(Filename.str());
    if (!Input) {
        errs() << "Could not read source call arguments " << Filename << '\n';
        report_fatal_error("Failed to load CFG source call arguments");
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
            StringRef(Fields[2]).getAsInteger(10, Column) ||
            (Fields[4] != "0" && Fields[4] != "1")) {
            errs() << "Invalid source call argument record: " << Line << '\n';
            report_fatal_error("Malformed CFG source call arguments");
        }

        SourceArgumentList SourceArguments(Fields.begin() + 5, Fields.end());
        std::string Path = normalizeSourcePath(Fields[0]);
        std::string Callee = normalizedFunctionName(Fields[3]);
        ArgumentsByLocation.ByLocation[
            {Path, LineNumber, Column, Callee}]
            .insert(SourceArguments);
        ArgumentsByLocation.ByLine[{Path, LineNumber, Callee}].insert(
            SourceArguments);
        if (Fields[4] == "1") {
            ArgumentsByLocation.StaticInlineByLine[
                {Path, LineNumber, Callee}]
                .insert(SourceArguments);
        }
    }
    if (Input.bad()) {
        errs() << "Error while reading source call arguments " << Filename
               << '\n';
        report_fatal_error("Failed to load CFG source call arguments");
    }
    return ArgumentsByLocation;
}

CFGVariableAccesses readCFGVariableAccesses(StringRef Filename) {
    CFGVariableAccesses AccessesByLine;
    if (Filename.empty()) {
        return AccessesByLine;
    }

    std::ifstream Input(Filename.str());
    if (!Input) {
        errs() << "Could not read variable accesses " << Filename << '\n';
        report_fatal_error("Failed to load CFG variable accesses");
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
        if (Fields.size() != 5 ||
            StringRef(Fields[1]).getAsInteger(10, LineNumber) ||
            StringRef(Fields[2]).getAsInteger(10, Column) ||
            (Fields[3] != "R" && Fields[3] != "W" && Fields[3] != "R/W")) {
            errs() << "Invalid source variable access record: " << Line
                   << '\n';
            report_fatal_error("Malformed CFG variable accesses");
        }
        (void)Column;
        std::string Path = normalizeSourcePath(Fields[0]);
        std::string Access = "(";
        Access += Fields[3];
        Access += ", ";
        Access += Fields[4];
        Access += ")";
        AccessesByLine.ByLine[{Path, LineNumber}].insert(std::move(Access));
    }
    if (Input.bad()) {
        errs() << "Error while reading variable accesses " << Filename << '\n';
        report_fatal_error("Failed to load CFG variable accesses");
    }
    return AccessesByLine;
}

const SourceArgumentList *findSourceArguments(
    const CallBase &Call, const Function &Callee,
    const CFGSourceArguments &ArgumentsByLocation) {
    DebugLoc Location = Call.getDebugLoc();
    if (!Location || !Location->getScope() ||
        !Location->getScope()->getFile()) {
        return nullptr;
    }

    const std::string Path = sourcePath(*Location->getScope()->getFile());
    const std::string CalleeName =
        normalizedFunctionName(Callee.getName());
    auto FindUniqueMatchingArguments =
        [&Call](const std::set<SourceArgumentList> &Candidates)
        -> const SourceArgumentList * {
        const SourceArgumentList *Match = nullptr;
        for (const SourceArgumentList &Candidate : Candidates) {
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
        return FindUniqueMatchingArguments(Exact->second);
    }

    auto ByLine = ArgumentsByLocation.ByLine.find(
        {Path, Location->getLine(), CalleeName});
    if (ByLine == ArgumentsByLocation.ByLine.end()) {
        return nullptr;
    }
    return FindUniqueMatchingArguments(ByLine->second);
}

std::string formatSourceCall(StringRef Callee,
                             const SourceArgumentList &Arguments) {
    std::string Formatted = Callee.str() + "(";
    for (size_t Index = 0; Index < Arguments.size(); ++Index) {
        if (Index != 0) {
            Formatted += ", ";
        }
        Formatted += Arguments[Index];
    }
    Formatted += ")";
    return Formatted;
}

std::vector<std::string> staticInlineCallsForLocation(
    const std::string &Path, unsigned Line,
    const CFGSourceArguments &ArgumentsByLocation) {
    std::set<std::string> Calls;
    for (const auto &[Key, ArgumentSets] :
         ArgumentsByLocation.StaticInlineByLine) {
        const auto &[CallPath, CallLine, Callee] = Key;
        if (CallPath != Path || CallLine != Line) {
            continue;
        }
        for (const SourceArgumentList &Arguments : ArgumentSets) {
            Calls.insert(formatSourceCall(Callee, Arguments));
        }
    }
    return std::vector<std::string>(Calls.begin(), Calls.end());
}

std::vector<std::string> lockAccessesForCall(
    const Function &API, const Instruction &Instruction,
    const CFGAccessSummaries &Summaries) {
    const auto *Call = dyn_cast<CallBase>(&Instruction);
    const Function *Callee = Call ? Call->getCalledFunction() : nullptr;
    DebugLoc Location = Call ? Call->getDebugLoc() : DebugLoc();
    if (!Callee || !Location || !Location->getScope() ||
        !Location->getScope()->getFile()) {
        return {};
    }

    const std::string APIName = normalizedFunctionName(API.getName());
    const std::string Path =
        sourcePath(*Location->getScope()->getFile());
    const std::string CalleeName =
        normalizedFunctionName(Callee->getName());
    auto Exact = Summaries.ByLocation.find(
        {APIName, Path, Location->getLine(), Location->getColumn(),
         CalleeName});
    if (Exact != Summaries.ByLocation.end()) {
        return std::vector<std::string>(Exact->second.begin(),
                                        Exact->second.end());
    }

    auto ByLine = Summaries.ByLine.find(
        {APIName, Path, Location->getLine(), CalleeName});
    if (ByLine == Summaries.ByLine.end() || ByLine->second.empty()) {
        return {};
    }
    const std::set<std::string> *UniqueEffects = nullptr;
    for (const auto &[Column, Effects] : ByLine->second) {
        (void)Column;
        if (UniqueEffects && *UniqueEffects != Effects) {
            return {};
        }
        UniqueEffects = &Effects;
    }
    return std::vector<std::string>(UniqueEffects->begin(),
                                    UniqueEffects->end());
}

std::string escapeDot(StringRef Text) {
    std::string Escaped;
    Escaped.reserve(Text.size());
    for (char Character : Text) {
        switch (Character) {
        case '\\':
            Escaped += "\\\\";
            break;
        case '"':
            Escaped += "\\\"";
            break;
        case '\n':
            Escaped += "\\n";
            break;
        case '\r':
            break;
        default:
            Escaped += Character;
            break;
        }
    }
    return Escaped;
}

std::string escapeHTML(StringRef Text) {
    std::string Escaped;
    Escaped.reserve(Text.size());
    for (char Character : Text) {
        switch (Character) {
        case '&':
            Escaped += "&amp;";
            break;
        case '<':
            Escaped += "&lt;";
            break;
        case '>':
            Escaped += "&gt;";
            break;
        case '"':
            Escaped += "&quot;";
            break;
        default:
            Escaped += Character;
            break;
        }
    }
    return Escaped;
}

std::string htmlCFGLabel(StringRef Label) {
    std::string HTML =
        "<TABLE BORDER=\"0\" CELLBORDER=\"0\" CELLSPACING=\"0\" CELLPADDING=\"1\">";
    size_t Start = 0;
    while (Start <= Label.size()) {
        size_t End = Label.find('\n', Start);
        if (End == StringRef::npos) {
            End = Label.size();
        }
        StringRef Line = Label.slice(Start, End);
        StringRef Content = Line.trim();
        if (!Content.empty()) {
            bool IsSourceCall =
                Content.take_front(12) == "source call:";
            bool IsStaticInlineCall =
                Content.take_front(19) == "static inline call:";
            bool IsAccessTuple =
                Content.take_front(4) == "(R, " ||
                Content.take_front(4) == "(W, " ||
                Content.take_front(5) == "(R/W,";
            bool IsIndented = Line.take_front(2) == "  ";
            if (IsIndented) {
                Line = Line.drop_front(2);
            }

            HTML += "<TR><TD ALIGN=\"LEFT\"><FONT FACE=\"Courier\"";
            if (IsSourceCall) {
                HTML += " COLOR=\"blue\"";
            } else if (IsStaticInlineCall) {
                HTML += " COLOR=\"green\"";
            } else if (IsAccessTuple) {
                HTML += " COLOR=\"red\"";
            }
            HTML += ">";
            if (IsIndented) {
                HTML += "&#160;&#160;";
            }
            HTML += escapeHTML(Line);
            HTML += "</FONT></TD></TR>";
        }
        if (End == Label.size()) {
            break;
        }
        Start = End + 1;
    }
    HTML += "</TABLE>";
    return HTML;
}

std::string blockName(const BasicBlock &BB) {
    if (BB.hasName()) {
        return BB.getName().str();
    }
    std::string Name;
    raw_string_ostream Output(Name);
    BB.printAsOperand(Output, false);
    return Output.str();
}

MDNode *sourceMetadata(const BasicBlock &BB) {
    const Instruction *Terminator = BB.getTerminator();
    return Terminator ? Terminator->getMetadata(SourceMetadataKind) : nullptr;
}

StringRef sourceAnnotation(const BasicBlock &BB) {
    MDNode *Metadata = sourceMetadata(BB);
    if (!Metadata || Metadata->getNumOperands() == 0) {
        return {};
    }
    auto *Annotation = dyn_cast<MDString>(Metadata->getOperand(0));
    return Annotation ? Annotation->getString() : StringRef();
}

class AddSourceLineMetadataPass
    : public PassInfoMixin<AddSourceLineMetadataPass> {
public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        LLVMContext &Context = M.getContext();

        for (Function &F : M) {
            if (F.isDeclaration()) {
                continue;
            }

            for (BasicBlock &BB : F) {
                const DILocation *Location = nullptr;
                for (Instruction &I : BB) {
                    if (DebugLoc DebugLocation = I.getDebugLoc()) {
                        Location = DebugLocation.get();
                        break;
                    }
                }

                if (!Location || Location->getLine() == 0) {
                    continue;
                }

                const DIScope *Scope = Location->getScope();
                StringRef Filename =
                    Scope ? Scope->getFilename() : StringRef();
                if (!Filename.empty()) {
                    Filename = sys::path::filename(Filename);
                }

                std::string Annotation =
                    Filename.empty()
                        ? (Twine("line ") + Twine(Location->getLine())).str()
                        : (Twine(Filename) + ":" +
                           Twine(Location->getLine()))
                              .str();
                auto *Metadata = MDNode::get(
                    Context, MDString::get(Context, Annotation));
                BB.getTerminator()->setMetadata(SourceMetadataKind, Metadata);
            }
        }

        return PreservedAnalyses::none();
    }
};

class PrintAnnotatedCFGPass : public PassInfoMixin<PrintAnnotatedCFGPass> {
    bool writeCFG(Function &F, StringRef DotExecutable,
                  const CFGAccessSummaries &AccessSummaries,
                  const CFGSourceArguments &SourceArgumentsByLocation,
                  const CFGVariableAccesses &VariableAccessesByLine) {
        SmallString<256> DotPath(CFGOutputDirectory);
        sys::path::append(DotPath, F.getName() + ".dot");
        SmallString<256> SVGPath(CFGOutputDirectory);
        sys::path::append(SVGPath, F.getName() + ".svg");

        std::error_code Error;
        raw_fd_ostream Output(DotPath, Error, sys::fs::OF_Text);
        if (Error) {
            errs() << "Could not write CFG DOT file " << DotPath << ": "
                   << Error.message() << '\n';
            return false;
        }

        DenseMap<const BasicBlock *, unsigned> BlockIndices;
        unsigned Index = 0;
        for (const BasicBlock &BB : F) {
            BlockIndices[&BB] = Index++;
        }

        Output << "digraph \"CFG for '" << escapeDot(F.getName())
               << "' function\" {\n"
               << "\tgraph [rankdir=TB];\n"
               << "\tnode [shape=box, fontname=\"Courier\"];\n";

        for (const BasicBlock &BB : F) {
            unsigned BlockIndex = BlockIndices.lookup(&BB);
            std::string Label = "BB " + blockName(BB);
            if (StringRef Annotation = sourceAnnotation(BB);
                !Annotation.empty()) {
                Label += "\n";
                Label += Annotation.str();
            }
            std::set<std::string> BlockVariableAccesses;
            std::set<std::string> BlockStaticInlineCalls;
            for (const Instruction &I : BB) {
                if (DebugLoc Location = I.getDebugLoc();
                    Location && Location->getScope() &&
                    Location->getScope()->getFile()) {
                    std::string LocationPath =
                        sourcePath(*Location->getScope()->getFile());
                    auto Accesses = VariableAccessesByLine.ByLine.find(
                        {LocationPath, Location->getLine()});
                    if (Accesses != VariableAccessesByLine.ByLine.end()) {
                        BlockVariableAccesses.insert(Accesses->second.begin(),
                                                     Accesses->second.end());
                    }
                    for (const std::string &Call :
                         staticInlineCallsForLocation(
                             LocationPath, Location->getLine(),
                             SourceArgumentsByLocation)) {
                        BlockStaticInlineCalls.insert(Call);
                    }
                }
                if (&I == BB.getTerminator()) {
                    for (const std::string &Access : BlockVariableAccesses) {
                        Label += "\n  ";
                        Label += Access;
                    }
                }

                const auto *Call = dyn_cast<CallBase>(&I);
                const Function *Callee =
                    Call ? Call->getCalledFunction() : nullptr;
                const SourceArgumentList *SourceArguments =
                    Call && Callee
                        ? findSourceArguments(*Call, *Callee,
                                              SourceArgumentsByLocation)
                        : nullptr;
                std::vector<std::string> LockAccesses =
                    lockAccessesForCall(F, I, AccessSummaries);
                std::string InstructionText;
                raw_string_ostream InstructionOutput(InstructionText);
                I.print(InstructionOutput);
                Label += "\n";
                Label += InstructionOutput.str();
                if (SourceArguments) {
                    Label += "\n  source call: ";
                    Label += formatSourceCall(
                        normalizedFunctionName(Callee->getName()),
                        *SourceArguments);
                }
                for (const std::string &Access : LockAccesses) {
                    Label += "\n  ";
                    Label += Access;
                }
            }
            for (const std::string &Call : BlockStaticInlineCalls) {
                Label += "\n  static inline call: ";
                Label += Call;
            }

            Output << "\tbb" << BlockIndex << " [label=<"
                   << htmlCFGLabel(Label) << ">];\n";
        }

        for (const BasicBlock &BB : F) {
            unsigned SourceIndex = BlockIndices.lookup(&BB);
            const Instruction *Terminator = BB.getTerminator();
            for (unsigned SuccessorIndex = 0;
                 SuccessorIndex < Terminator->getNumSuccessors();
                 ++SuccessorIndex) {
                const BasicBlock *Successor =
                    Terminator->getSuccessor(SuccessorIndex);
                Output << "\tbb" << SourceIndex << " -> bb"
                       << BlockIndices.lookup(Successor);

                if (Terminator->getOpcodeName() == StringRef("br") &&
                    Terminator->getNumSuccessors() == 2) {
                    Output << " [label=\""
                           << (SuccessorIndex == 0 ? "true" : "false") << "\"]";
                }
                Output << ";\n";
            }
        }
        Output << "}\n";
        Output.close();
        if (Output.has_error()) {
            errs() << "Could not finish CFG DOT file " << DotPath << '\n';
            return false;
        }

        SmallVector<StringRef, 5> Arguments{
            DotExecutable, "-Tsvg", DotPath, "-o", SVGPath};
        int Result = sys::ExecuteAndWait(DotExecutable, Arguments);
        if (Result != 0) {
            errs() << "Graphviz failed to create " << SVGPath << " (exit "
                   << Result << ")\n";
            return false;
        }
        outs() << "Wrote annotated CFG " << SVGPath << '\n';
        return true;
    }

public:
    PreservedAnalyses run(Module &M, ModuleAnalysisManager &) {
        std::error_code Error =
            sys::fs::create_directories(CFGOutputDirectory);
        if (Error) {
            errs() << "Could not create CFG output directory "
                   << CFGOutputDirectory << ": " << Error.message() << '\n';
            report_fatal_error("Failed to prepare CFG output directory");
        }

        auto DotExecutable = sys::findProgramByName(CFGDotProgram);
        if (!DotExecutable) {
            errs() << "Could not find Graphviz executable '"
                   << CFGDotProgram << "': "
                   << DotExecutable.getError().message() << '\n';
            report_fatal_error("Could not locate Graphviz dot");
        }

        const CFGAccessSummaries AccessSummaries =
            readCFGAccessSummaries(LockAccessSummaryFile);
        const CFGSourceArguments SourceArgumentsByLocation =
            readCFGSourceArguments(SourceCallArgumentsFile);
        const CFGVariableAccesses VariableAccessesByLine =
            readCFGVariableAccesses(VariableAccessesFile);
        bool Success = true;
        for (Function &F : M) {
            if (!F.isDeclaration()) {
                Success &= writeCFG(F, *DotExecutable, AccessSummaries,
                                    SourceArgumentsByLocation,
                                    VariableAccessesByLine);
            }
        }
        if (!Success) {
            report_fatal_error("Failed to print one or more annotated CFGs");
        }
        return PreservedAnalyses::all();
    }
};

} // namespace

extern "C" LLVM_ATTRIBUTE_WEAK PassPluginLibraryInfo llvmGetPassPluginInfo() {
    return {
        LLVM_PLUGIN_API_VERSION,
        "CFGAnnotations",
        LLVM_VERSION_STRING,
        [](PassBuilder &Builder) {
            Builder.registerPipelineParsingCallback(
                [](StringRef Name, ModulePassManager &Manager,
                   ArrayRef<PassBuilder::PipelineElement>) {
                    if (Name == "add-source-line-metadata") {
                        Manager.addPass(AddSourceLineMetadataPass());
                        return true;
                    }
                    if (Name == "print-annotated-cfg") {
                        Manager.addPass(PrintAnnotatedCFGPass());
                        return true;
                    }
                    return false;
                });
        }};
}
