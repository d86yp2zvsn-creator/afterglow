{
  description = "Afterglow: a native port of The Duskbloods made by static recompilation";

  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-unstable";
  inputs.rust-overlay.url = "github:oxalica/rust-overlay";
  inputs.rust-overlay.inputs.nixpkgs.follows = "nixpkgs";

  outputs = { self, nixpkgs, rust-overlay }:
    let
      system = "x86_64-linux";
      pkgs = nixpkgs.legacyPackages.${system}.extend rust-overlay.overlays.default;
      lib = pkgs.lib;
      # The launcher's gpui 0.3.0 needs trim_prefix_suffix and drop_guard, stable since rustc 1.100.0.
      rustVersion = "1.100.0";
      rust = lib.warnIf (!lib.versionOlder pkgs.rustc.version rustVersion)
        "afterglow: nixpkgs rustc ${pkgs.rustc.version} is not older than the pinned ${rustVersion}, so rust-overlay can be dropped"
        pkgs.rust-bin.stable.${rustVersion}.default.override { targets = [ "x86_64-pc-windows-gnu" ]; };
      python = pkgs.python3.withPackages (p: [ p.lz4 ]);
      toolchain = [ pkgs.clang pkgs.lld pkgs.llvm pkgs.pkg-config python pkgs.librsvg ];   # llvm: llvm-cxxfilt/llvm-nm/llvm-profdata; librsvg: icon
      gameLibs = [ pkgs.SDL2 pkgs.sdl3 pkgs.ffmpeg pkgs.libopus pkgs.openssl ];   # sdl3: loaded first at run time (window icon)
      buildEnv = {
        VULKAN_HEADERS_DIR = "${pkgs.vulkan-headers}";
        SPIRV_HEADERS_DIR = "${pkgs.spirv-headers}";
        VMA_DIR = "${pkgs.vulkan-memory-allocator}";
        VULKAN_LOADER_DIR = "${pkgs.vulkan-loader}";
        HOS_GCC_DIR = "${pkgs.gcc.cc}";   # libatomic.a for build.py
        PKG_CONFIG_PATH = lib.makeSearchPath "lib/pkgconfig" (map lib.getDev gameLibs);
      };

      # libraries gpui loads at run time (dlopen), not just links against
      runtimeLibs = with pkgs; [ wayland libxkbcommon vulkan-loader fontconfig freetype libxcb libx11 zstd alsa-lib ];
      # windows cross build: rustc's windows-gnu target asks for -l:libpthread.a, which mingw's gcc
      # does not search on its own
      mingw = pkgs.pkgsCross.mingwW64;
      mingwLinker = pkgs.writeShellScript "x86_64-w64-mingw32-cc" ''
        exec ${mingw.stdenv.cc}/bin/x86_64-w64-mingw32-gcc "$@" -L${mingw.windows.pthreads}/lib
      '';
      afterglow = pkgs.stdenv.mkDerivation {
        pname = "afterglow";
        version = "0-unstable-${self.shortRev or "dirty"}";
        src = self;
        nativeBuildInputs = toolchain ++ [ pkgs.makeWrapper ];
        env = buildEnv;
        dontConfigure = true;
        dontPatchELF = true;   # keeps the vulkan-loader runpath: the renderer dlopens libvulkan, so shrink-rpath drops it

        # The renderer and the lifter's translator library build from source alone; the game is lifted
        # from the user's own dump at run time, so no game code enters the store.
        buildPhase = ''
          runHook preBuild
          WORK_DIR=$PWD/work python3 scripts/build_vk.py -j $NIX_BUILD_CORES
          python3 -c 'import sys; sys.path[:0] = ["third_party/a64-kit/lift"]; import build_emit; build_emit.build()'
          runHook postBuild
        '';

        # tests/ is not installed: the PAC lowering check runs here instead of shipping 1.6 MB of test sources
        doCheck = true;
        checkPhase = ''
          runHook preCheck
          python3 -m unittest tests.test_pac
          runHook postCheck
        '';

        installPhase = ''
          runHook preInstall
          share=$out/share/afterglow
          mkdir -p $share $out/lib/afterglow $out/bin
          cp -r scripts lifter host third_party branding $share/
          # host sources include these four gpu headers by relative path
          cp --parents gpu/vk/vk_api.h gpu/render/rx_nvn.h gpu/render/nvn_api.h gpu/render/rx_bc7_block.h $share/
          cp work/afterglow_vk.so $out/lib/afterglow/
          substitute ${./scripts/afterglow.sh} $out/bin/afterglow \
            --subst-var-by share $share --subst-var-by lib $out/lib/afterglow
          chmod +x $out/bin/afterglow
          wrapProgram $out/bin/afterglow --prefix PATH : ${lib.makeBinPath toolchain} \
            ${lib.concatStringsSep " " (lib.mapAttrsToList (k: v: "--set-default ${k} ${lib.escapeShellArg v}") buildEnv)} \
            --set PYTHONDONTWRITEBYTECODE 1
          runHook postInstall
        '';

        meta = {
          description = "Native port of The Duskbloods by static recompilation (bring your own game dump)";
          license = lib.licenses.gpl3Plus;
          platforms = [ system ];
          mainProgram = "afterglow";
        };
      };
      # The launcher is a Rust/gpui GUI: pkg-config finds freetype/fontconfig at link time and
      # gpui dlopens libwayland-client, libvulkan and libxkbcommon at run time, so the packaged
      # binary needs runtimeLibs on LD_LIBRARY_PATH outside `nix develop` too.
      rustPlatform = pkgs.makeRustPlatform { cargo = rust; rustc = rust; };
      # build.rs compiles ooz and the controller shims from the repo beside tools/launcher,
      # so the source keeps the repo layout and cargo builds from tools/launcher.
      launcherSrc = lib.fileset.toSource {
        root = ./.;
        fileset = lib.fileset.unions [
          ./tools/launcher
          ./host/hos_sdl.c
          ./host/pad_sdl.c
          ./host/hid_map.h
          ./host/hos.h
          ./host/hos_sdl.h
          ./host/posix
          ./gpu/vk/vk_api.h
          ./gpu/render/rx_nvn.h
          ./gpu/render/nvn_api.h
          ./third_party/ooz
          ./branding/afterglow.ico
          ./branding/afterglow-sigil.svg
        ];
      };
      afterglow-launcher = rustPlatform.buildRustPackage {
        pname = "afterglow-launcher";
        version = "0-unstable-${self.shortRev or "dirty"}";
        src = launcherSrc;
        cargoRoot = "tools/launcher";
        buildAndTestSubdir = "tools/launcher";
        cargoLock.lockFile = ./tools/launcher/Cargo.lock;
        nativeBuildInputs = [ pkgs.pkg-config pkgs.makeWrapper ];
        buildInputs = runtimeLibs ++ [ pkgs.fontconfig pkgs.freetype ];
        doCheck = true;
        postInstall = ''
          # online_package_test is the Windows test driver, not a shipped tool.
          rm -f $out/bin/online_package_test
          # The launcher shells out to python3 (Lift/Build: build.py imports lz4 and ctypes/numpy,
          # build_vk.py links with clang/lld) and starts afterglow_vk.so and duskbloods_game from
          # the UI, so both shipped binaries need what the `afterglow` wrapper has: the toolchain
          # on PATH, the store paths build.py reads, and LIBRARY_PATH for clang/lld linking.
          for bin in afterglow-launcher ag_launcher; do
            wrapProgram $out/bin/$bin \
              --prefix PATH : ${lib.makeBinPath toolchain} \
              --prefix LD_LIBRARY_PATH : ${lib.makeLibraryPath (runtimeLibs ++ gameLibs ++ [ pkgs.gcc.cc.lib ])} \
              --prefix LIBRARY_PATH : ${lib.makeLibraryPath (gameLibs ++ [ pkgs.gcc.cc.lib ])} \
              ${lib.concatStringsSep " " (lib.mapAttrsToList (k: v: "--set-default ${k} ${lib.escapeShellArg v}") buildEnv)} \
              --set-default AFTERGLOW_PACKAGED_REPO ${afterglow}/share/afterglow \
              --set-default AFTERGLOW_PACKAGED_VK ${afterglow}/lib/afterglow/afterglow_vk.so \
              --set-default PYTHONDONTWRITEBYTECODE 1
          done
          install -Dm644 ${./branding/afterglow-sigil.svg} $out/share/icons/hicolor/scalable/apps/afterglow-launcher.svg
          install -d $out/share/applications
          cat > $out/share/applications/afterglow-launcher.desktop <<'EOF'
          [Desktop Entry]
          Type=Application
          Name=Afterglow
          Comment=Afterglow launcher
          Exec=afterglow-launcher
          Icon=afterglow-launcher
          StartupWMClass=afterglow-launcher
          Terminal=false
          Categories=Game;
          EOF
        '';
        meta = {
          description = "Afterglow launcher (Rust/gpui)";
          license = lib.licenses.gpl3Plus;
          platforms = [ system ];
          mainProgram = "afterglow-launcher";
        };
      };
    in
    {
      packages.${system} = {
        afterglow = afterglow;
        afterglow-launcher = afterglow-launcher;
        # meta comes from afterglow, so mainProgram stays "afterglow"
        default = pkgs.symlinkJoin {
          name = "afterglow-${afterglow.version}";
          paths = [ afterglow afterglow-launcher ];
          meta = afterglow.meta;
        };
      };

      devShells.${system}.default = pkgs.mkShell {
        # rust builds tools/launcher; the rest are the native libraries gpui links against
        packages = toolchain ++ gameLibs ++ [
          rust pkgs.cmake mingw.stdenv.cc
          pkgs.vulkan-tools
        ];
        buildInputs = runtimeLibs;
        # gpui dlopens libwayland-client, libvulkan and libxkbcommon at run time, so the devShell
        # has to put them on LD_LIBRARY_PATH; nix develop only tracks two of the inputs otherwise.
        shellHook = ''
          export LD_LIBRARY_PATH=${lib.makeLibraryPath runtimeLibs}''${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}
          # mingw.stdenv.cc's setup hook exports CC to the cross compiler last, so cc-rs builds
          # host C shims (wayland-backend's log_shim) as COFF objects and the link fails; pin the
          # host tools and keep the cross ones in the per-target variables cargo reads.
          export CC=gcc CXX=g++
          export CC_x86_64_pc_windows_gnu=x86_64-w64-mingw32-gcc
          export CXX_x86_64_pc_windows_gnu=x86_64-w64-mingw32-g++
          # cargo build --target x86_64-pc-windows-gnu
          export CARGO_TARGET_X86_64_PC_WINDOWS_GNU_LINKER=${mingwLinker}
          export AR_x86_64_pc_windows_gnu=x86_64-w64-mingw32-ar
        '';
        env = buildEnv;
      };
    };
}
