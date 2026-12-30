// SPDX-License-Identifier: BSD-2-Clause-Patent
// Shared status code between NativeUfs and NativeRamBlock when LUN 0 has no internal "macos" partition.
#pragma once

namespace external_root {

// Returned by extern "C" native_ufs_store_result() when LUN 0 has a valid GPT without an internal "macos" partition.
constexpr int kUfsRootNoMacos = -2;

}  // namespace external_root
