{
  description = "game-mod-libs: libraries for native game mods";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";

  outputs = {nixpkgs, ...}: let
    systems = ["x86_64-linux" "aarch64-linux" "x86_64-darwin" "aarch64-darwin"];
    forAll = f:
      nixpkgs.lib.genAttrs systems (system:
        f (import nixpkgs {
          inherit system;
          # The dev shell cross-compiles for Windows against Microsoft's CRT and Windows SDK, which
          # nixpkgs downloads only once you accept the Microsoft Visual Studio license
          # (https://visualstudio.microsoft.com/license-terms/mt644918/). Using this shell means you do.
          config.microsoftVisualStudioLicenseAccepted = true;
          config.allowUnfreePredicate = pkg: builtins.elem (nixpkgs.lib.getName pkg) ["win-sdk" "xwin-fetch-msvc"];
        }));
  in {
    devShells = forAll (pkgs: let
      # what the native preset and its tests need
      native = with pkgs;
        [cmake ninja go-task] # go-task: `task`, the commands in Taskfile.yaml
        ++ [ccache] # the compiler cache CI's builds use (CMAKE_<LANG>_COMPILER_LAUNCHER in ci.yml)
        ++ [gcovr] # the native tests' coverage (task coverage)
        ++ [python3] # tools/: the marker check (task markers)
        # Archipelago's generator and server (an x86_64 AppImage) for archipelago/tests/smoke-test.sh
        ++ lib.optional (stdenv.hostPlatform.system == "x86_64-linux") archipelago;
    in {
      # mkShell: stdenv's compiler builds the portable libraries natively (the native preset)
      default = pkgs.mkShell {
        packages =
          [
            pkgs.llvmPackages.clang-unwrapped # clang-cl
            pkgs.llvmPackages.bintools-unwrapped # lld-link, llvm-rc, llvm-mt
          ]
          # the linters of each language's guide (docs/standards/style.md; task lint)
          ++ (with pkgs; [cpplint python3Packages.pylint shellcheck markdownlint-cli2])
          ++ native;
        # read by cmake/clang-cl-cross.cmake
        WINSDK_DIR = pkgs.windows.sdk;
      };
      # Just the native preset and its tests (task build, task test), without the Windows cross
      # toolchain and SDK; task verify needs the default shell, for clang-tidy on the cross build.
      native = pkgs.mkShell {packages = native;};
    });

    # `nix fmt`: clang-format (the dev shell's, so versions match) for C/C++, gersemi for CMake
    # (`.gersemirc`), alejandra for Nix, ruff for Python and its imports (`ruff.toml`). Markdown is
    # only checked (task lint-markdown): markdownlint's fixes turn `__init__` outside code into
    # bold. `nix fmt -- --check` changes nothing and fails if a file isn't formatted. Files not
    # tracked yet are included, so a new file is formatted before its first commit.
    formatter = forAll (pkgs:
      pkgs.writeShellApplication {
        name = "fmt";
        runtimeInputs = [pkgs.llvmPackages.clang-unwrapped pkgs.gersemi pkgs.alejandra pkgs.ruff];
        text = ''
          cd "$(git rev-parse --show-toplevel)"
          files() { git ls-files -z --cached --others --exclude-standard -- "$@"; }
          if [[ ''${1:-} == --check ]]; then
            status=0
            files '*.c' '*.cc' '*.h' '*.hpp' | xargs -0 -r clang-format --dry-run -Werror || status=1
            files 'CMakeLists.txt' '*/CMakeLists.txt' '*.cmake' | xargs -0 -r gersemi --check -q || status=1
            files '*.nix' | xargs -0 -r alejandra -q --check || status=1
            files '*.py' | xargs -0 -r ruff format -q --check || status=1
            files '*.py' | xargs -0 -r ruff check -q || status=1
            ((status == 0)) || echo "Not formatted: run task fmt" >&2
            exit "$status"
          fi
          files '*.c' '*.cc' '*.h' '*.hpp' | xargs -0 -r clang-format -i
          files 'CMakeLists.txt' '*/CMakeLists.txt' '*.cmake' | xargs -0 -r gersemi -i -q
          files '*.nix' | xargs -0 -r alejandra -q
          files '*.py' | xargs -0 -r ruff check -q --fix
          files '*.py' | xargs -0 -r ruff format -q
        '';
      });
  };
}
