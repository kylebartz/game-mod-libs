{
  description = "mod-hot-reload: hot-reload mod DLLs inside a running game";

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
    devShells = forAll (pkgs: {
      default = pkgs.mkShellNoCC {
        packages = with pkgs; [
          llvmPackages.clang-unwrapped # clang-cl
          llvmPackages.bintools-unwrapped # lld-link, llvm-rc, llvm-mt
          cmake
          ninja
        ];
        # read by cmake/clang-cl-cross.cmake
        WINSDK_DIR = pkgs.windows.sdk;
      };
    });

    formatter = forAll (pkgs: pkgs.alejandra);
  };
}
