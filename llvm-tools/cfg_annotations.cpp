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

using namespace llvm;

namespace {

cl::opt<std::string> CFGOutputDirectory(
    "cfg-output-dir", cl::desc("Directory for annotated CFG .dot and .svg files"),
    cl::init("."));
cl::opt<std::string> CFGDotProgram(
    "cfg-dot-program", cl::desc("Graphviz dot executable"), cl::init("dot"));

constexpr StringLiteral SourceMetadataKind = "cfg.source";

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
    bool writeCFG(Function &F, StringRef DotExecutable) {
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
            for (const Instruction &I : BB) {
                std::string InstructionText;
                raw_string_ostream InstructionOutput(InstructionText);
                I.print(InstructionOutput);
                Label += "\n";
                Label += InstructionOutput.str();
            }

            Output << "\tbb" << BlockIndex << " [label=\""
                   << escapeDot(Label) << "\"];\n";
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

        bool Success = true;
        for (Function &F : M) {
            if (!F.isDeclaration()) {
                Success &= writeCFG(F, *DotExecutable);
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
