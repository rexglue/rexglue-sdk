# Variants

A title can have several releases whose executables differ, such as a Western and an Asian release whose functions sit at other addresses. Each such release is a variant. One project can recompile every variant of its title into one executable. At launch the executable runs the variant whose code matches the game files, and refuses any other game executable before guest code runs.

A project that supports one release needs no variant tables, and nothing on this page applies to it.

## How a Variant Is Identified

The [section digest](../runtime/lifecycle.md#load) of the executable identifies a variant. It changes only when the code changes. Every disc and every pressing of the same code has the same section digest. The media ID of the XEX header differs between discs and between pressings and does not identify the code.

Codegen reads the section digest of the executable of each variant. `TitleRuntime::Load` reads the section digest of the game executable and selects the variant with the same digest (see [Load](../runtime/lifecycle.md#load)).

## Adding a Variant

These steps turn the project `foobar` with one entrypoint into a project with two variants, `global` and `asia`.

1. Replace `[entrypoint]` with one `[variant.<name>]` table per variant, and set `out_directory_path` at the top level. See [Variants](../reference/manifest.md#variants) for the keys and rules.

    ```toml
    out_directory_path = "generated"

    [project]
    name = "foobar"
    hook_sources = ["src"]

    [variant.global.entrypoint]
    file_path = "assets/global/default.xex"
    includes = ["config/global/functions.toml", "config/global/addresses.toml"]

    [variant.asia.entrypoint]
    file_path = "assets/asia/default.xex"
    includes = ["config/asia/functions.toml", "config/asia/addresses.toml"]
    ```

2. Move every entry keyed by a guest address, such as `[functions]`, `[shim]` or `[[midasm_hook]]`, from the top level of the manifest into the files that each variant includes. Each variant has its own addresses, and codegen refuses these entries at the top level.
3. Give every hooked function the same name in the `[functions]` table of each variant. A hook binds to that name in every variant.
4. Name each mid function hook site and branch target in an `[addresses]` table of each variant, and use the name in `REX_MIDASM_AT`.

    ```toml
    # config/global/addresses.toml
    [addresses]
    kScoreSite = 0x82000100
    ```

    ```cpp
    REX_MIDASM_AT(BumpCount, kScoreSite, before, r3, r4);
    ```

5. In `src/main.cpp`, pass every variant module to `TitleApp` with `GetRecompiledModules()` in place of `GetRecompiledModule()`.

    ```cpp
    FoobarApp() : TitleApp("foobar", GetRecompiledModules()) {}
    ```

6. Point the build at the top level `out_directory_path`.
    - In `CMakeLists.txt`, set the [`OUTPUT_DIR`](../reference/cmake.md#rexglue_project) of `rexglue_project` to that folder. A project made by `rexglue init` has `OUTPUT_DIR generated/default`. Change it to `OUTPUT_DIR generated`.
    - In `src/main.cpp`, include `foobar_init.h` from that folder, `generated/foobar_init.h` in place of `generated/default/foobar_init.h`.
7. Build the project. Codegen writes one generated tree per variant (see [Variants](generated-code.md#variants) under Generated Code).

Run the program with the files of either release. The log reports the selected variant and the disc of the game executable, with a line such as `Variant asia, media ID 08058981, disc 1 of 3`.

## Hooks and Host Code

Hooks and host code compile once and serve every variant.

- A hook binds to the function of the same name in every variant. A hook on a function that one variant does not name fails the link with the undefined symbol `rex_named_<variant>_<name>`, such as `rex_named_asia_LoadConfig`. A `sub_` name stands for an address, and a hook on one fails the same way.
- Generated code calls a hook with no extra step, as in a project with one release. On macOS each call to a hook takes one extra jump.
- Host code that calls a guest function by name, such as the original of a `REX_DETOUR` or a function of `REX_IMPORT`, goes through one jump to the selected variant.
- A function pointer that host code takes by name, such as `&__imp__LoadConfig`, points at that jump. A call through it reaches the selected variant. It never equals a pointer from the [function table](generated-code.md#function-table).
- Every variant shares the kernel exports. Replace a kernel export with `REX_EXPORT` or its stub forms, never with `REX_HOOK`.

### Named Addresses

An [`[addresses]`](../reference/manifest.md#addresses) table names guest addresses, with its own values in each variant. Codegen writes the names into `foobar_addresses.h` for host code.

- `REX_MIDASM_AT` takes a name as its address and as its branch target. With two or more variants, a literal address there fails codegen.
- `REX_GUEST_GLOBAL` takes a name or a literal. With variants, an access through a name reads the address of the selected variant. A literal is the same address in every variant.
- `rex::ppc::AddressOf(name)` returns the address of a name. Use it in place of a `constexpr` constant for an address that differs between variants.

With variants, `Load` sets every name when it selects the variant. A read of a name before `Load`, such as in a table that host code builds at static initialization, stops the program with the message "the guest address kScoreSite was read before Load". Build such tables after `Load`. A call by name before `Load` stops the program the same way, with the message "A guest function was called by name before Load".

A project without variants can hold an `[addresses]` table at the top level. Its names are compile time constants.

## Limits

- A manifest holds at most eight variants.
- A variant name is an identifier. Codegen refuses some names, such as `linux`, a name that starts with `_`, and a name that starts with another variant name and `_`. See [Variants](../reference/manifest.md#variants) for the rules.
- A manifest with variants cannot list DLL modules.
- Every variant needs a section digest, and two variants cannot share one.
- A run of the app runs one variant. After a `Load` selects a variant, a `Load` of another variant fails until a [reload](../app/app-lifecycle.md#reload). A `Load` that fails after the variant module started keeps that variant selected. To switch games, change `title.game_root` and request a reload. The next run loads the variant whose digest matches.
- Each variant compiles its whole generated tree. Every variant adds to the build time and to the size of the executable.

## Troubleshooting

| Message | Cause |
|---|---|
| Undefined symbol `rex_named_asia_LoadConfig` at link | A hook names a function that the `[functions]` table of `asia` does not name. |
| "variant 'asia' has no address name 'kScoreSite'", with a file and line | A `REX_MIDASM_AT` at that line uses a name that the `[addresses]` table of `asia` lacks. |
| "a hook site needs an address name in a project with variants" | A `REX_MIDASM_AT` has a literal address or branch target. |
| "Variant 'asia' has no address name 'kScoreSite', which variant 'global' has" | An `[addresses]` table lacks a name that another variant has. |
| "Variants 'global' and 'asia' have the same section digest" | Two variant tables give the same executable. |
| "no variant has the section digest ..., the variants are ..." | The game files are of a release that the project does not build. |
| "the variant cannot be selected, the game executable is missing or has no section digest" | `title.entry` gives no executable under `game:`, or one without a XEX security header. |
| "variant asia cannot load, variant global was selected earlier in this run, request a reload to switch" | An earlier `Load` selected another variant, including a `Load` that failed after the variant module started. |
