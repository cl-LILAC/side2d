#pragma once

namespace side2 {

// External supervised updater and verified rollback helper entry point.
// Subcommands:
//   apply  --candidate <bin> --sha256 <hex> --release-root <dir>
//          --state-dir <dir> --socket <path> [options...]
//   resume --release-root <dir> --state-dir <dir> --socket <path> [options...]
//   status --release-root <dir> --state-dir <dir>
int side2_updater_main(int argc, char **argv);

} // namespace side2
