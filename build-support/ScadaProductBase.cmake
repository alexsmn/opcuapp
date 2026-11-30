# The build settings a product needs, wherever it is built from.
#
# These used to come from the superproject's root `CMakeLists.txt`, which meant
# a product built on its own silently lost them and a product built inside
# another silently inherited the CONSUMER's — `third_party/net` compiled at
# `core`'s C++ standard and was cppchecked against `core`'s suppressions file, a
# file it does not have. Owning them per product fixes both halves.
#
# Two calls, and the order matters:
#
#   scada_product_prologue()   BEFORE project()
#   scada_product_base()       immediately after project()
#
# The split is forced by the vcpkg toolchain, which runs inside `project()` and
# reads `VCPKG_TARGET_TRIPLET`, `VCPKG_INSTALLED_DIR` and the manifest variables
# at that moment. A machine config included after `project()` would be read too
# late to set any of them, so the prologue exists to get `.scada-local.cmake` in
# before the toolchain. Anything that needs to know the compiler — MSVC search
# paths, cppcheck — has to wait for the base call.
#
# The base settings split in two as well:
#
#   always            the product's own compilation contract — C++ standard,
#                     platform definitions. These must hold however the product
#                     is built, including spliced into a consumer.
#   top-level only    whole-build policy — warnings-as-errors, output layout,
#                     linker flags. A consumed product must not impose these on
#                     the consumer that added it.
#
# See docs/adr/0011-standalone-product-builds.md.

include_guard(GLOBAL)

include("${CMAKE_CURRENT_LIST_DIR}/ScadaLocal.cmake")

# Captured here because CMAKE_CURRENT_LIST_DIR names the kit only while this
# file is being read; scada_qt_import_offscreen_platform_into_tests() below
# reads it back from the global property when a product calls it.
set_property(GLOBAL PROPERTY SCADA_QT_OFFSCREEN_PLATFORM_CONFIG
  "${CMAKE_CURRENT_LIST_DIR}/qt_offscreen_platform.json")

# Before `project()`. Reads the machine config, but only for the product being
# built directly: when this product has been spliced into a consumer, the
# consumer already read it, and re-reading would let a consumed product's
# prologue overwrite cache variables the consumer chose.
#
# `PROJECT_NAME` is the test. At this point in a top-level product no `project()`
# has run at all; in a consumed one the consumer's is already in scope.
macro(scada_product_prologue)
  if(NOT DEFINED PROJECT_NAME)
    # First, because it is the failure a reader cannot diagnose from CMake's
    # own output -- and because it has to happen before project() reads the
    # toolchain file. See scada_check_vcpkg_toolchain() in ScadaLocal.cmake.
    scada_check_vcpkg_toolchain()
    scada_include_local_config()
    scada_apply_overlay_ports()
  endif()
endmacro()

# Puts the tree's vcpkg overlay ports on `VCPKG_OVERLAY_PORTS`, for whichever
# layout this product is being built in.
#
# The overlays in `ports/` are local overrides of upstream vcpkg ports, carried
# until upstream takes each fix (see `ports/README.md`). vcpkg finds them
# through `overlay-ports` in the `vcpkg-configuration.json` it reads from the
# MANIFEST directory -- and until ADR 0011 phase 6 there was one manifest, at
# the tree root, with the config beside it. Since phase 6 every product carries
# its own `vcpkg.json`, so every product is its own manifest root, and the
# tree-root config is no longer next to any of them. All 25 then resolved
# against unpatched upstream ports, silently: an `opentelemetry-cpp` without
# the then-carried `restore-metric-reader-shutdown-lock.patch` stalled
# `MeterProvider` shutdown for a whole export interval, which presented as a
# ~60 s shutdown in a deployed tier and as a hang in `scada_metrics_unittests`.
# (That overlay was dropped in the 2026-11-07 vcpkg bump, once upstream 1.29.0
# carried the fix; `ports/README.md` has the record.)
#
# Setting the variable here rather than committing a `vcpkg-configuration.json`
# per product is what keeps ONE statement of the overlay path. It also avoids a
# path that must be written differently per layout: `SCADA_PRODUCT_SEARCH_ROOT`
# is the tree root in the monorepo and the product root in an export, and both
# layouts put `ports/` directly beneath it (the export carries it -- see
# `tools/export/products.toml`).
#
# The `IS_DIRECTORY` guard is not defensive tidiness: vcpkg rejects an overlay
# path that is not an existing directory ("Overlay path ... must be an existing
# directory"), so an unguarded value would break every configure of a tree
# without `ports/` -- which is what this one becomes the day the last overlay is
# dropped.
#
# Appended, not assigned, so a `-D` on the command line or a value from
# `.scada-local.cmake` survives. A plain variable is enough: the vcpkg toolchain
# does `set(VCPKG_OVERLAY_PORTS "${VCPKG_OVERLAY_PORTS}" CACHE STRING ... FORCE)`
# inside `project()`, which reads whatever is in scope here. Listing the same
# directory twice is harmless, and does happen -- the superproject root and
# every export still carry a `vcpkg-configuration.json` naming `./ports`.
macro(scada_apply_overlay_ports)
  if(NOT DEFINED SCADA_PRODUCT_SEARCH_ROOT)
    message(FATAL_ERROR
      "scada_product_prologue(): SCADA_PRODUCT_SEARCH_ROOT is not set. "
      "Include build-support/ScadaProducts.cmake before "
      "build-support/ScadaProductBase.cmake.")
  endif()
  if(IS_DIRECTORY "${SCADA_PRODUCT_SEARCH_ROOT}/ports")
    list(APPEND VCPKG_OVERLAY_PORTS "${SCADA_PRODUCT_SEARCH_ROOT}/ports")
    list(REMOVE_DUPLICATES VCPKG_OVERLAY_PORTS)
  endif()
endmacro()

# `scada_product_base([CXX_STANDARD <n>])`
#
# The standard is a per-product decision, not a tree-wide one, although every
# product in this tree takes the default of 23 (since 2026-11-21, when
# `display` and `graph_qt` left C++20). Passing it here rather than letting a
# product set `CMAKE_CXX_STANDARD` after the call is what makes it hold when the
# product is spliced into a consumer that uses a different one — which is half
# of the settings leak this file exists to close.
macro(scada_product_base)
  if(NOT DEFINED PROJECT_NAME)
    message(FATAL_ERROR
      "scada_product_base() must be called after project().")
  endif()

  cmake_parse_arguments(_scada_base "" "CXX_STANDARD" "" ${ARGN})
  if(_scada_base_UNPARSED_ARGUMENTS)
    message(FATAL_ERROR
      "scada_product_base(): unexpected arguments "
      "'${_scada_base_UNPARSED_ARGUMENTS}'")
  endif()
  if(NOT _scada_base_CXX_STANDARD)
    set(_scada_base_CXX_STANDARD 23)
  endif()

  # --- always ---------------------------------------------------------------

  set(CMAKE_CXX_STANDARD ${_scada_base_CXX_STANDARD})
  set(CMAKE_CXX_STANDARD_REQUIRED ON)

  if(WIN32)
    add_definitions(
      # Required for `DiscardVirtualMemory`.
      -DWINBLUE_KBSPRING14
      -DWINVER=0x0603
      -D_WIN32_WINNT=0x0603
      -D_MSVC_STL_HARDENING
      # MSVC deprecates standard C functions -- getenv, strcpy, fopen -- in
      # favour of its own `_s` variants (C4996), which under /WX fails the
      # build on portable code: client_paths.cpp and a common test did, on the
      # client's first Windows CI build (scada-client run 36306873339).
      -D_CRT_SECURE_NO_WARNINGS
    )
  else()
    add_compile_options(-fPIC)
  endif()

  # Two lifetime defects nothing else here reports, as errors rather than as
  # warnings, because a warning on macOS is a warning nobody reads (backlog
  # 725). Here in the always-applied block, so a product spliced into a
  # consumer is checked with the consumer's flags.
  #
  # -Wnon-virtual-dtor: a class with virtual functions and a public
  # non-virtual destructor. Deleting a derived object through such a base is
  # undefined behaviour, and clang's own delete-through-base diagnostic is
  # silent inside std::default_delete, which is a system header -- so a
  # std::unique_ptr<Base> owning a derived object reported nothing. The tree
  # had two: CommandHandler leaked every per-view command router on tab close,
  # and FileManager (both fixed 2026-09-07).
  #
  # -Wunused-value (Clang only): a discarded [[nodiscard]]-typed value, which
  # for an Awaitable<T> means a coroutine that never runs. Clang reports it
  # under this group, not under -Wunused-result, so -Werror=unused-result does
  # not reach it (measured with AppleClang 21.0.0, 2026-09-27). GCC reports
  # the same discard as -Wunused-result, which it enables by default and which
  # scada_base's -Werror already makes fatal on Linux; that is how the client's
  # auto-reconnect was found dead (09b7e852e). -Werror=unused-result makes the
  # function-level [[nodiscard]] fatal here too, so macOS rejects what the
  # Linux build already does. See CLAUDE.md, "An Awaitable<T> is lazy".
  #
  # -Werror=non-virtual-dtor is for Clang and GCC alike. The tree was swept
  # clean under AppleClang (2026-09-27), then under g++-14 in ubuntu:24.04
  # (2026-11-08): every TU in the seven tier cross-build databases with the
  # real x86_64-linux-gnu-g++-14 command lines, plus every macOS database
  # (client, designer, display, ...) replayed under native g++-14 -- zero
  # sites, with a planted polymorphic struct reported under both compilers.
  # GCC 14, like Clang, stays quiet on a final class and on a protected
  # destructor, so the two agree on the shapes the tree uses. MSVC has no
  # equivalent switch and was not surveyed.
  #
  # The two unused-* errors stay Clang only: on Linux GCC already reports the
  # discard as -Wunused-result, which scada_base's PUBLIC -Werror makes fatal.
  #
  # -Wdangling, -Wdangling-gsl (Clang only): a view or reference bound to a
  # temporary that dies at the end of the statement. No unit test reliably sees
  # one -- a short string lives inside its own object, so its bytes survive the
  # scope and an assertion on them still passes. Two shipped in the client as
  # warnings nobody read (fixed in cae703640); the group also carries
  # -Wreturn-stack-address. Swept clean under AppleClang 21 on 2026-11-15: every
  # macOS compile database (core, common, client, designer, display, the
  # framework, the tiers' host trees, third_party) replayed with -fsyntax-only:
  # zero sites in the 1,140 TUs that parsed, with a planted
  # string_view-of-temporary reported. Seven framework TUs did not parse
  # against those trees' stale generated headers and were covered only by the
  # framework rebuild that landed this. GCC is not covered: its similarly named
  # -Wdangling-reference is a different check and was not surveyed.
  if(NOT MSVC AND CMAKE_CXX_COMPILER_ID MATCHES "Clang|GNU")
    add_compile_options($<$<COMPILE_LANGUAGE:CXX>:-Werror=non-virtual-dtor>)
  endif()
  if(CMAKE_CXX_COMPILER_ID MATCHES "Clang" AND NOT MSVC)
    add_compile_options(
      $<$<COMPILE_LANGUAGE:CXX>:-Werror=unused-value>
      $<$<COMPILE_LANGUAGE:CXX>:-Werror=unused-result>
      $<$<COMPILE_LANGUAGE:CXX>:-Werror=dangling>
      $<$<COMPILE_LANGUAGE:CXX>:-Werror=dangling-gsl>)
  endif()

  # MSVC reads source in the system code page unless told otherwise, and every
  # source here is UTF-8: without /utf-8 a literal like u8"Привет" is
  # re-encoded as if it were Windows-1252, which is how three of opcuapp's
  # OpcuaStreamUtfTest cases failed on the first Windows CI run to execute them
  # (opcuapp run 36304168339). /Zc:__cplusplus with it because Qt passes both
  # to everything that links it (QtFlagHandlingHelpers.cmake), so a target
  # linking Qt and a precompiled header built without them disagreed -- C2855
  # "inconsistent with precompiled header" across the whole of the client's
  # aui_qt (scada-client run 36291938922). Here, in the always-applied block,
  # so a product spliced into a consumer compiles with the same flags as the
  # consumer's Qt targets.
  if(MSVC)
    add_compile_options(/utf-8 /Zc:__cplusplus)
    # /bigobj: heavily templated translation units -- gmock-based tests,
    # coroutine-dense sources -- exceed the COFF section limit (C1128); three
    # of the client's tests did (scada-client run 36326279025). It only lifts
    # the limit, and costs nothing when unneeded.
    add_compile_options(/bigobj)
  endif()

  # --- top-level only -------------------------------------------------------

  if(PROJECT_IS_TOP_LEVEL)
    scada_pin_vcpkg_single_config_libraries()

    set(CMAKE_BUILD_WITH_INSTALL_RPATH ON)
    set(Boost_NO_WARN_NEW_VERSIONS ON)
    set(VCPKG_APPLOCAL_DEPS ON CACHE BOOL
        "Copy dependencies next to executables." FORCE)
    set_property(GLOBAL PROPERTY USE_FOLDERS ON)

    # One `bin/` per product build tree — NOT one shared across products.
    # ADR 0011 chose per-product output with no staging, so whoever needs a
    # binary is told its path rather than finding it in a common directory.
    set(CMAKE_ARCHIVE_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    set(CMAKE_LIBRARY_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")
    set(CMAKE_RUNTIME_OUTPUT_DIRECTORY "${CMAKE_BINARY_DIR}/bin/$<CONFIG>")

    if(WIN32)
      add_compile_options(/WX)
      set(CMAKE_EXE_LINKER_FLAGS "${CMAKE_EXE_LINKER_FLAGS} /SAFESEH:NO")
      set(CMAKE_CXX_FLAGS_DEBUG "${CMAKE_CXX_FLAGS_DEBUG} /MDd /JMC /sdl")
      set(CMAKE_CXX_FLAGS_RELEASE "${CMAKE_CXX_FLAGS_RELEASE} /MD")
    endif()

    scada_apply_msvc_search_paths()
    scada_configure_cppcheck()

    # Genuine out-of-tree SDKs — the OPC Foundation stack, midl and the Classic
    # OPC client that common/opc and common/vidicon need on Windows. They are
    # not products of this tree, so the resolver cannot find them by name and
    # they have no place in `.scada-tree`; the machine config names where this
    # machine keeps them. This replaces the `$env{THIRD_PARTY}` indirection the
    # old presets carried.
    if(SCADA_EXTRA_MODULE_PATH)
      list(APPEND CMAKE_MODULE_PATH ${SCADA_EXTRA_MODULE_PATH})
    endif()
  endif()
endmacro()

# `scada_pin_vcpkg_single_config_libraries()`
#
# Makes the libraries that are found by a single `find_library` -- rather than
# through a package's own per-config CMake targets -- link the RELEASE build in
# Release and the DEBUG build in Debug. Called once, before any
# `find_package()`, from `scada_product_base()`.
#
# Why it is needed: every product configures with "Ninja Multi-Config", so
# `CMAKE_BUILD_TYPE` is undefined, and vcpkg's toolchain then puts
# `<installed>/<triplet>/debug` AHEAD of `<installed>/<triplet>` in
# `CMAKE_PREFIX_PATH` ("Debug build: Put Debug paths before Release paths", in
# `z_vcpkg_add_vcpkg_to_cmake_path`, scripts/buildsystems/vcpkg.cmake). A
# package with a CMake config (Boost, gRPC, protobuf...) is unaffected -- its
# targets carry IMPORTED_LOCATION_RELEASE/_DEBUG. A library found by ONE
# `find_library` gets one path, the debug one, for every configuration:
#
# - OpenSSL. vcpkg's wrapper does a bare `find_library(OPENSSL_CRYPTO_LIBRARY
#   NAMES crypto)` everywhere but MSVC, and CMake's FindOpenSSL then gives
#   `OpenSSL::Crypto` / `OpenSSL::SSL` only a config-less IMPORTED_LOCATION.
#   Measured 2026-09-27 (backlog 853): `impl-Release.ninja` named
#   `debug/lib/libcrypto.a` 278 times in scada-server-framework, 18 in core,
#   138 in client, and the release library never.
# - libb2, which Qt Core links privately and finds through pkg-config (Qt's
#   `FindLibb2.cmake`); `pkg_check_modules` searches `debug/lib/pkgconfig`
#   first for the same reason. Seen in the client only.
#
# The fix is to answer those lookups before they run:
#
# - OpenSSL: seed the cache with the release libraries, which FindOpenSSL uses
#   as the config-less location (so Release, RelWithDebInfo and MinSizeRel all
#   get it), and set the `LIB_EAY_LIBRARY_{RELEASE,DEBUG}` /
#   `SSL_EAY_LIBRARY_{RELEASE,DEBUG}` variables FindOpenSSL reads when it
#   creates its targets on every platform, so Debug gets IMPORTED_LOCATION_DEBUG.
#   A cached value pointing into `debug/` -- every tree configured before this
#   existed -- is replaced; any other cached value is the user's and is kept.
#   Skipped under MSVC, where vcpkg's wrapper already finds both builds.
# - libb2: create `Libb2::Libb2` as a GLOBAL per-config imported target. Qt's
#   `FindLibb2.cmake` returns early when that target exists.
#
# Either is skipped when the library is not installed in both builds (a
# release-only triplet, or a product that does not depend on it).
function(scada_pin_vcpkg_single_config_libraries)
  if(NOT DEFINED VCPKG_INSTALLED_DIR OR NOT VCPKG_TARGET_TRIPLET)
    return()
  endif()
  set(_release "${VCPKG_INSTALLED_DIR}/${VCPKG_TARGET_TRIPLET}")
  set(_debug "${_release}/debug")

  # Absolute paths into the installed tree: no re-rooting under
  # CMAKE_FIND_ROOT_PATH (the Linux cross-build sets it) and no cache entry.
  macro(_scada_find_in out root)
    find_library(${out} NAMES ${ARGN} PATHS "${root}/lib"
      NO_DEFAULT_PATH NO_CMAKE_FIND_ROOT_PATH NO_CACHE)
  endmacro()

  if(NOT MSVC)
    _scada_find_in(_crypto_release "${_release}" crypto)
    _scada_find_in(_crypto_debug "${_debug}" crypto)
    _scada_find_in(_ssl_release "${_release}" ssl)
    _scada_find_in(_ssl_debug "${_debug}" ssl)
    if(_crypto_release AND _crypto_debug AND _ssl_release AND _ssl_debug)
      foreach(_pair IN ITEMS "OPENSSL_CRYPTO_LIBRARY;${_crypto_release}"
                             "OPENSSL_SSL_LIBRARY;${_ssl_release}")
        list(GET _pair 0 _var)
        list(GET _pair 1 _path)
        if(NOT ${_var} OR "${${_var}}" MATCHES "/debug/lib/")
          set(${_var} "${_path}" CACHE FILEPATH
              "OpenSSL library (release build; Debug is pinned separately)"
              FORCE)
        endif()
      endforeach()
      set(LIB_EAY_LIBRARY_RELEASE "${_crypto_release}" PARENT_SCOPE)
      set(LIB_EAY_LIBRARY_DEBUG "${_crypto_debug}" PARENT_SCOPE)
      set(SSL_EAY_LIBRARY_RELEASE "${_ssl_release}" PARENT_SCOPE)
      set(SSL_EAY_LIBRARY_DEBUG "${_ssl_debug}" PARENT_SCOPE)
    endif()
  endif()

  _scada_find_in(_b2_release "${_release}" b2 libb2)
  _scada_find_in(_b2_debug "${_debug}" b2 libb2)
  if(_b2_release AND _b2_debug AND NOT TARGET Libb2::Libb2)
    add_library(Libb2::Libb2 UNKNOWN IMPORTED GLOBAL)
    set_target_properties(Libb2::Libb2 PROPERTIES
      IMPORTED_CONFIGURATIONS "RELEASE;DEBUG"
      IMPORTED_LOCATION "${_b2_release}"
      IMPORTED_LOCATION_RELEASE "${_b2_release}"
      IMPORTED_LOCATION_DEBUG "${_b2_debug}"
      INTERFACE_INCLUDE_DIRECTORIES "${_release}/include")
  endif()
endfunction()

# Static analysis against the nearest suppressions file, walking up.
#
# Opt-in (`SCADA_ENABLE_CPPCHECK`, typically set in the local config) because
# cppcheck is not installed everywhere and a customer building an export should
# not need it.
#
# Resolution is clang-format's rule, deliberately: start at the product root and
# walk up to `SCADA_PRODUCT_SEARCH_ROOT`, taking the first file found. Nearest
# wins, so a product that owns one still gets its own and never a consumer's --
# `core`, `client` and `common` do. What changed on 2026-08-26 is the other 20
# products, which own none: they used to get NO suppressions file at all, and
# now inherit the tree's. That is what this file already claimed was happening
# -- CLAUDE.md's cppcheck paragraph cites the `missingIncludeSystem` suppression
# as the reason a missing system header is tolerated, which was true only for
# the three products that carried their own copy of it.
#
# The walk is bounded by `SCADA_PRODUCT_SEARCH_ROOT` rather than running to the
# filesystem root, which is the same bound `scada_apply_overlay_ports` uses and
# the reason an export behaves identically: the search root is the tree root in
# the monorepo and the product root in an export, and `tools/export/products.toml`
# gives every product that owns no suppressions file a copy of the tree's at
# exactly that spot. A product that owns one is deliberately NOT given the
# tree's as well -- two sources mapping to one export path is resolved by
# fast-import ordering, not by anything guaranteed.
function(scada_configure_cppcheck)
  if(NOT SCADA_ENABLE_CPPCHECK)
    return()
  endif()

  if(SCADA_CPPCHECK_EXECUTABLE)
    set(_exe "${SCADA_CPPCHECK_EXECUTABLE}")
  else()
    find_program(SCADA_CPPCHECK_PROGRAM cppcheck REQUIRED)
    set(_exe "${SCADA_CPPCHECK_PROGRAM}")
  endif()

  # Bound the walk at the search root. Without it a product configured from
  # outside the tree would climb into the user's home directory looking for a
  # dotfile, which is exactly the accident clang-format's unbounded walk makes.
  if(DEFINED SCADA_PRODUCT_SEARCH_ROOT)
    get_filename_component(_stop "${SCADA_PRODUCT_SEARCH_ROOT}" ABSOLUTE)
  else()
    set(_stop "${PROJECT_SOURCE_DIR}")
  endif()

  set(_suppressions "")
  set(_dir "${PROJECT_SOURCE_DIR}")
  while(NOT _suppressions)
    foreach(_candidate IN ITEMS
        "${_dir}/cppcheck-suppressions.txt"
        "${_dir}/.cppcheck-suppressions")
      if(EXISTS "${_candidate}")
        set(_suppressions "${_candidate}")
        break()
      endif()
    endforeach()
    if(_suppressions OR _dir STREQUAL _stop)
      break()
    endif()
    get_filename_component(_parent "${_dir}/.." ABSOLUTE)
    # Reaching the filesystem root means PROJECT_SOURCE_DIR was never under the
    # search root, so there is nothing above left to check.
    if(_parent STREQUAL _dir)
      break()
    endif()
    set(_dir "${_parent}")
  endwhile()

  set(_cmd "${_exe}" "--enable=warning,performance,portability" "--inline-suppr"
           "--error-exitcode=1")
  if(_suppressions)
    list(APPEND _cmd "--suppressions-list=${_suppressions}")
  else()
    message(STATUS
      "cppcheck: ${PROJECT_NAME} has no suppressions file; running without one")
  endif()
  set(CMAKE_CXX_CPPCHECK "${_cmd}" PARENT_SCOPE)
endfunction()

# scada_skip_linting_begin() / scada_skip_linting_end()
#
# Brackets code whose targets must not be linted -- in practice a
# find_package() that splices a consumed product, or a vendor SDK, into this
# one -- and restores the previous state afterwards:
#
#   scada_skip_linting_begin()
#   find_package(ScadaCommon REQUIRED)
#   scada_skip_linting_end()
#
# Why not `set(CMAKE_SKIP_LINTING ON)`, which is what these call sites used to
# say: that variable and the SKIP_LINTING target property it initializes only
# exist from CMake 4.2
# (https://cmake.org/cmake/help/latest/prop_tgt/SKIP_LINTING.html, "Added in
# version 4.2"; verified 2026-10-24). On anything older it is an ordinary variable nobody reads, so
# the bracketed product was cppchecked anyway -- silently, because a linter
# that runs is indistinguishable from one that was meant to. So this also
# blanks the linter variables themselves, which initialize the matching target
# properties at target creation on every CMake version, and sets
# CMAKE_SKIP_LINTING for the versions that read it.
#
# Blanked with `set(<var> "")` rather than unset, because unsetting a normal
# variable uncovers a cache entry of the same name -- which is exactly where a
# `-DCMAKE_CXX_CLANG_TIDY=...` on the command line lives.
#
# Restoring the previous state, rather than switching linting back on, is the
# other half of the fix. The old `set(CMAKE_SKIP_LINTING OFF)` re-enabled
# linting for the rest of the directory even when the whole directory was
# already a consumed product being skipped: `common` brackets its own
# find_package()s, so when the framework spliced `common` in, `common`'s OFF
# turned linting back on for `common`'s own targets. Pairs nest, in one scope
# or across add_subdirectory().
macro(scada_skip_linting_begin)
  if(NOT DEFINED _scada_skip_linting_depth)
    set(_scada_skip_linting_depth 0)
  endif()
  math(EXPR _scada_skip_linting_depth "${_scada_skip_linting_depth} + 1")
  get_property(_scada_skip_vars GLOBAL PROPERTY SCADA_SKIP_LINTING_VARIABLES)
  foreach(_scada_skip_var IN LISTS _scada_skip_vars)
    set(_scada_skip_saved "_scada_skip_linting_${_scada_skip_linting_depth}_${_scada_skip_var}")
    if(DEFINED ${_scada_skip_var})
      set(${_scada_skip_saved}_defined TRUE)
      set(${_scada_skip_saved} "${${_scada_skip_var}}")
    else()
      set(${_scada_skip_saved}_defined FALSE)
    endif()
    set(${_scada_skip_var} "")
  endforeach()
  set(CMAKE_SKIP_LINTING ON)
  unset(_scada_skip_vars)
  unset(_scada_skip_var)
  unset(_scada_skip_saved)
endmacro()

macro(scada_skip_linting_end)
  if(NOT _scada_skip_linting_depth)
    message(FATAL_ERROR
      "scada_skip_linting_end() without a matching scada_skip_linting_begin()")
  endif()
  get_property(_scada_skip_vars GLOBAL PROPERTY SCADA_SKIP_LINTING_VARIABLES)
  foreach(_scada_skip_var IN LISTS _scada_skip_vars)
    set(_scada_skip_saved "_scada_skip_linting_${_scada_skip_linting_depth}_${_scada_skip_var}")
    if(${_scada_skip_saved}_defined)
      set(${_scada_skip_var} "${${_scada_skip_saved}}")
    else()
      # Back to unset, which uncovers a cache entry if there is one -- the
      # state before scada_skip_linting_begin() blanked it.
      unset(${_scada_skip_var})
    endif()
    unset(${_scada_skip_saved})
    unset(${_scada_skip_saved}_defined)
  endforeach()
  math(EXPR _scada_skip_linting_depth "${_scada_skip_linting_depth} - 1")
  unset(_scada_skip_vars)
  unset(_scada_skip_var)
  unset(_scada_skip_saved)
endmacro()

# What scada_skip_linting_begin() saves, blanks and restores: CMAKE_SKIP_LINTING
# itself, and the variables that initialize each linter's target property
# (https://cmake.org/cmake/help/latest/prop_sf/SKIP_LINTING.html lists the
# linters SKIP_LINTING covers; verified 2026-10-24). Naming a linter an older
# CMake does not know is harmless: the variable is just never read. A global
# property rather than a variable, so a macro expanded in any scope sees it.
set(_scada_skip_vars CMAKE_SKIP_LINTING)
foreach(_scada_lang IN ITEMS C CXX OBJC OBJCXX)
  foreach(_scada_linter IN ITEMS CLANG_TIDY CPPCHECK CPPLINT
      INCLUDE_WHAT_YOU_USE ICSTAT PVS_STUDIO)
    list(APPEND _scada_skip_vars "CMAKE_${_scada_lang}_${_scada_linter}")
  endforeach()
endforeach()
set_property(GLOBAL PROPERTY SCADA_SKIP_LINTING_VARIABLES "${_scada_skip_vars}")
unset(_scada_skip_vars)
unset(_scada_lang)
unset(_scada_linter)

# scada_qt_import_offscreen_platform_into_tests()
#
# Links Qt's `offscreen` platform plugin into every test executable this
# product defines, so the tests can run with `QT_QPA_PLATFORM=offscreen`.
# Call it at the END of the product's root CMakeLists.txt, after every
# add_subdirectory(), because it works on the targets that exist by then.
#
# Why a test needs it. With a static Qt only the platform plugins Qt considers
# default for the host are linked in -- cocoa on macOS, windows on Windows --
# and a process asked for any other one aborts inside QApplication's
# constructor with `Could not find the Qt platform plugin "offscreen"`. The
# client's `client_qt` and `client_screenshot_generator` each name the plugin
# for that reason; this does the same for the test binaries, whose entry points
# default to the offscreen platform on macOS -- `scada_qt_offscreen_platform.h`
# beside this file, which every product reaches by putting this directory on
# its test targets' include path, plus the client's Qt-native equivalent in
# `aui/test/qt/app_environment.h` -- so that a `ctest` run stops
# bouncing a Dock icon and stealing focus once per case.
#
# Which targets. Every EXECUTABLE named `*_unittests` or `*_tests` the walk
# reaches -- the two test-binary naming conventions the tree uses
# (`scada_orphan_unittests_check` scans the same two) -- including the ones a
# consumed product brought in.
#
# It skipped those until 2026-09-20, keying on SOURCE_DIR being inside
# PROJECT_SOURCE_DIR, with the comment "their tests are theirs, and the ones
# this tree has are Qt-free anyway". Both halves were wrong. A spliced
# product's tests are compiled by THIS build and run out of THIS build tree
# whoever wrote them, so ownership was never the question; and two of them are
# not Qt-free -- `view_manager_qt_unittests` and `graph_qt_unittests` are both
# spliced into the client build through `aui`, and each constructs a
# `QApplication` in its own `main`. The gap was invisible because neither asks
# for the offscreen platform by itself, so it cost nothing until somebody set
# `QT_QPA_PLATFORM=offscreen` for a whole ctest run -- the obvious thing on a
# headless runner. Then each aborted inside `QApplication`'s constructor with
# `Could not find the Qt platform plugin "offscreen"`, and because
# `gtest_discover_tests` runs the binary at TEST time rather than at build
# time, that one abort failed the ENTIRE ctest invocation before a case ran.
# `client/.github/workflows/ci.yml` still avoids the variable and uses xvfb on
# Linux; that stays, but it is no longer the only thing holding the wall up.
# (Backlog 799, measured on macOS 2026-09-20.)
#
# On a Qt-free test binary the import is inert -- `qt_import_plugins` only
# records a target
# property that Qt's link-time conditions read, and those conditions are
# evaluated only when a Qt module is in the link closure -- so matching by
# name rather than by "links Qt" costs nothing and needs no transitive walk.
# With a shared Qt, `qt_import_plugins` is a no-op and the plugin loads from
# the plugin directory at runtime as it always did.
#
# Which screen. The plugin's built-in screen is 800x600, and
# `QWidget::restoreGeometry()` clamps a window to the screen it lands on, so
# a test that saves a 1000-wide window and expects it back gets 798 -- four
# Designer tests did. `qt_offscreen_platform.json` beside this file describes
# a 1920x1080 screen instead, and every imported target is told where it is
# through the `SCADA_QT_OFFSCREEN_PLATFORM_CONFIG` compile definition, which
# the entry points splice into `QT_QPA_PLATFORM=offscreen:configfile=<path>`.
# An absolute source path baked into a test binary is nothing new -- the
# goldens' directory arrives the same way -- and a test binary was never
# relocatable.
#
# The definition is also the entry points' only trigger: they force the
# offscreen platform when it is defined and leave the platform alone when it
# is not. Setting it here, on the target the plugin was just imported into,
# is what keeps the two halves from coming apart -- a build tree configured
# before this function existed compiles the header half without the link
# half, and had the header forced `offscreen` on its own, every widget test
# in that tree would have aborted at startup (measured: 345 failures in a
# peer's tree on 2026-09-07). Keep the definition and the import in this one
# loop body for that reason.
#
# Guarded the same way as the three sites above: a Qt build without the
# plugin, or a product that never found Qt, configures unchanged.
#
# The first case is a real one, and it is a MANIFEST question rather than a
# code one. qtbase gates `src/plugins/platforms/offscreen` on
# `QT_FEATURE_freetype`, so a product asking for `qtbase` with
# `default-features: false` and no `freetype` gets a Qt with cocoa and minimal
# in it and no offscreen plugin at all -- this call then silently does
# nothing, and every Qt test in that product runs on the native platform.
# `graph_qt` and `view_manager_qt` were both in exactly that position until
# 2026-09-20 and were covered only by accident, because the client, whose
# qtbase keeps its default features, is what splices them in (backlog 808).
# All six products with Qt tests now ask for the feature: `client` by keeping
# the defaults, `display`, `designer`, `graph_qt` and `view_manager_qt` by
# naming it, and `aui` through the closure it consumes (`core`, `graph_qt`). **A new product with Qt tests must do the same**, and nothing
# reports it if you forget -- the configure message below says how many
# targets were imported, and its absence is the only sign.
# `display/vcpkg.json`'s `$comment` is the reference for the mechanism.
function(scada_qt_import_offscreen_platform_into_tests)
  if(NOT COMMAND qt_import_plugins OR NOT TARGET Qt6::QOffscreenIntegrationPlugin)
    return()
  endif()

  get_property(_config GLOBAL PROPERTY SCADA_QT_OFFSCREEN_PLATFORM_CONFIG)
  if(NOT EXISTS "${_config}")
    message(FATAL_ERROR
      "scada_qt_import_offscreen_platform_into_tests(): the offscreen screen "
      "configuration is missing at ${_config}")
  endif()

  set(_pending "${CMAKE_CURRENT_SOURCE_DIR}")
  set(_imported "")
  while(_pending)
    list(POP_FRONT _pending _dir)
    get_property(_subdirs DIRECTORY "${_dir}" PROPERTY SUBDIRECTORIES)
    list(APPEND _pending ${_subdirs})

    get_property(_targets DIRECTORY "${_dir}" PROPERTY BUILDSYSTEM_TARGETS)
    foreach(_target IN LISTS _targets)
      if(NOT _target MATCHES "_unittests$|_tests$")
        continue()
      endif()
      get_target_property(_type "${_target}" TYPE)
      if(NOT _type STREQUAL "EXECUTABLE")
        continue()
      endif()
      qt_import_plugins("${_target}" INCLUDE Qt6::QOffscreenIntegrationPlugin)
      target_compile_definitions("${_target}" PRIVATE
        "SCADA_QT_OFFSCREEN_PLATFORM_CONFIG=\"${_config}\"")
      list(APPEND _imported "${_target}")
    endforeach()
  endwhile()

  list(LENGTH _imported _count)
  message(STATUS
    "${PROJECT_NAME}: offscreen platform plugin imported into ${_count} "
    "test executables")
endfunction()
