// Copyright 2026 The Propeller Authors.
//
// Licensed under the Apache License, Version 2.0 (the "License");
// you may not use this file except in compliance with the License.
// You may obtain a copy of the License at
//
//     http://www.apache.org/licenses/LICENSE-2.0
//
// Unless required by applicable law or agreed to in writing, software
// distributed under the License is distributed on an "AS IS" BASIS,
// WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
// See the License for the specific language governing permissions and
// limitations under the License.

#ifndef PROPELLER_CLONE_APPLICATOR_H_
#define PROPELLER_CLONE_APPLICATOR_H_

#include <memory>
#include <vector>

#include "absl/base/attributes.h"
#include "absl/base/nullability.h"
#include "absl/container/flat_hash_map.h"
#include "llvm/ADT/DenseMap.h"
#include "propeller/cfg.h"
#include "propeller/path_clone_evaluator.h"
#include "propeller/path_node.h"
#include "propeller/program_cfg.h"
#include "propeller/propeller_options.pb.h"
#include "propeller/propeller_statistics.h"

namespace propeller {

// Result of applying clonings to a `ProgramCfg`. `clone_cfgs_by_function_index`
// contains the resulting CFGs with clonings applied. `total_score_gain` is the
// total score gain from applying the clonings.
struct CloneApplicatorStats {
  llvm::DenseMap<int, std::unique_ptr<ControlFlowGraph>>
      clone_cfgs_by_function_index;
  double total_score_gain = 0;
};

// Evaluates and applies profitable path clonings to a `ProgramCfg`.
//
// Example usage:
//   CloneApplicator applicator(options, program_cfg, program_path_profile);
//   std::unique_ptr<ProgramCfg> new_cfg =
//       applicator.ApplyClonings(cloning_stats);
//
// Alternatively, for finer-grained control (e.g., in benchmarks):
//   auto clonings = applicator.EvaluateAllClonings();
//   CloneApplicatorStats stats =
//       applicator.ApplyClonings(std::move(clonings));
class CloneApplicator {
 public:
  // Does not take ownership of `program_cfg` or `program_path_profile`, which
  // must outlive this object.
  CloneApplicator(const PropellerOptions& propeller_options,
                  const ProgramCfg* absl_nonnull program_cfg
                      ABSL_ATTRIBUTE_LIFETIME_BOUND,
                  const ProgramPathProfile* absl_nonnull program_path_profile
                      ABSL_ATTRIBUTE_LIFETIME_BOUND);

  CloneApplicator(const CloneApplicator&) = delete;
  CloneApplicator& operator=(const CloneApplicator&) = delete;

  // Evaluates and returns all applicable and profitable clonings in
  // `program_path_profile_`. Returns these clonings in a map keyed by the
  // function index of the associated CFG.
  absl::flat_hash_map<int, std::vector<EvaluatedPathCloning>>
  EvaluateAllClonings() const;

  // Applies all profitable clonings in `clonings_by_function_index` to clones
  // of CFGs in `program_cfg_`. Returns a `CloneApplicatorStats` struct
  // containing the resulting CFGs with clonings applied and the total score
  // gain from applying the clonings.
  CloneApplicatorStats ApplyClonings(
      absl::flat_hash_map<int, std::vector<EvaluatedPathCloning>>
          clonings_by_function_index) const;

  // Evaluates and applies profitable clonings to `program_cfg_` and returns the
  // resulting `ProgramCfg`. Updates `cloning_stats` accordingly.
  std::unique_ptr<ProgramCfg> ApplyClonings(
      PropellerStats::CloningStats& cloning_stats) const;

 private:
  PropellerOptions propeller_options_;
  const ProgramCfg& program_cfg_;
  const ProgramPathProfile& program_path_profile_;
};

}  //  namespace propeller
#endif  // PROPELLER_CLONE_APPLICATOR_H_
