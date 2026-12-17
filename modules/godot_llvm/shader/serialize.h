#pragma once

#include "stage.h"

#include <llvm/ADT/DenseMap.h>
#include <mlir/IR/Value.h>

namespace shader_ir {
using Metadata = llvm::DenseMap<mlir::Operation *, TIntermNode *>;

void optimizeCalls(Stage &stage, mlir::Operation *module);
bool lowerStructured(Stage &stage, mlir::Operation *module, bool capture);
bool serialize(Stage &stage, mlir::Value root, const Metadata &metadata, std::vector<uint32_t> &words, bool capture);
} //namespace shader_ir
