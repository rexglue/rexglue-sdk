# Variants

Many games were released in several versions, such as a Western and an Asian release. The code of these releases differs, and the same function is at another address in each one. In the SDK, each release is a variant of the game.

One project can support several variants. Codegen translates the XEX of each variant, and the build puts all of them into one program. When the program starts a game, it selects the variant that matches the game files. You write your hooks once for all variants.

A project that supports a single release does not need variants.

## Adding a Variant

The following steps change the project `foobar` from one release to two, with the names `global` and `asia`.

1. In the manifest, replace the `[entrypoint]` table with a table for each variant. Set the output folder at the top level:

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

2. Move all tables that contain addresses, such as `[functions]` and `[shim]`, into the files that each variant includes, because the addresses differ.
3. Name the functions that you hook. Use the same name in the `[functions]` table of each variant:

    ```toml
    # config/global/functions.toml
    [functions]
    0x82009998 = { name = "LoadConfig" }
    ```

    ```toml
    # config/asia/functions.toml
    [functions]
    0x8200A5C0 = { name = "LoadConfig" }
    ```

4. Name the addresses of your mid function hooks in the same way. See [Named Addresses](#named-addresses).
5. In `CMakeLists.txt`, change the output folder to the one from the manifest:

    ```cmake
    rexglue_project(foobar OUTPUT_DIR generated)
    ```

6. In `src/main.cpp`, include the header from the new folder and pass all variants to the app class:

    ```cpp
    #include "generated/foobar_init.h"

    class FoobarApp : public rex::app::TitleApp {
     public:
      FoobarApp() : TitleApp("foobar", GetRecompiledModules()) {}
    };
    ```

7. In `src/foobar_hooks.cpp`, change the include to `generated/foobar_funcs.h`.
8. Build the project and run it with the files of each release. The log shows which variant the program selected:

    ```
    Variant asia, media ID 08058981, disc 1 of 3
    ```

See [Variants](../reference/manifest.md#variants) in the manifest reference for all keys and the rules for names.

## Selecting a Variant

The program identifies a variant by the section digest of the XEX, which is a hash of its code and data. All discs of a release that contain the same code have the same digest. If the game files match no variant, the program reports an error and does not start the game.

The program runs one variant at a time. To switch to the files of another release, change the setting `title.game_root` and request a [reload](../app/app-lifecycle.md#reload).

## Hooks and Host Code

A [function hook](hooks.md#function-hooks) or detour applies to the function with the same name in every variant. If a variant has no function with this name, the program does not link. A hook therefore cannot use a name such as `sub_82009998`, which contains an address.

`REX_IMPORT` calls the function in the variant that runs. Do not call a function of the game before the game loads. The program stops with the message `A guest function was called by name before Load`.

Kernel functions are the same for all variants. Replace them with [`REX_EXPORT`](hooks.md#export-macros), not with `REX_HOOK`.

In a project with variants, the address of a function that you name in C++, such as `&LoadConfig`, is never equal to its pointer in the [function table](generated-code.md#function-table). Do not compare the two.

### Named Addresses

An address in your code is different in each variant. Give it a name in the [`[addresses]`](../reference/manifest.md#addresses) table of each variant, and use the name in place of the number:

```toml
# config/global/addresses.toml
[addresses]
kScoreSite = 0x82000100
kFrameCount = 0x82A01234
```

```toml
# config/asia/addresses.toml
[addresses]
kScoreSite = 0x82000180
kFrameCount = 0x82A05678
```

All variants must define the same names. You can use a name in these places:

| Use | Example |
|---|---|
| Address or branch target of a [mid function hook](hooks.md#mid-function-hooks) | `REX_MIDASM_AT(BumpCount, kScoreSite, before, r3, r4);` |
| Global variable of the game | `REX_GUEST_GLOBAL(be_u32, frame_count, kFrameCount);` |
| Other code | `rex::ppc::AddressOf(kFrameCount)` |

For the last two, include `foobar_addresses.h` from the output folder. `REX_GUEST_GLOBAL` is in `rex/kernel/memory_view.h`.

The names have no value until the game loads. If your code reads one earlier, such as in the initialization of a global variable, the program stops with the message `the guest address kFrameCount was read before Load`.

A project without variants can use the `[addresses]` table too. The names are then constants that are always available.

## Limits

- A project can have up to eight variants.
- A project with variants cannot contain [DLL modules](../reference/glossary.md#dll-module).
- Each variant must have a different section digest.
- Each variant adds its own copy of the generated code, which increases the build time and the size of the program.

## Troubleshooting

| Message | Solution |
|---|---|
| Undefined symbol `rex_named_asia_LoadConfig` when the program links | Add the name `LoadConfig` to the `[functions]` table of the variant `asia`. |
| `variant 'asia' has no address name 'kScoreSite'` | Add the name to the `[addresses]` table of the variant `asia`. |
| `a hook site needs an address name in a project with variants` | Replace the number in `REX_MIDASM_AT` with a name. |
| `Variants 'global' and 'asia' have the same section digest ...` | The two XEX files contain the same code. Remove one of the variants. |
| `no variant has the section digest ..., the variants are ...` | The game files belong to a release that the project does not support. Set `title.game_root` to the files of a supported release, or [add a variant](#adding-a-variant) for this release. |
| `the variant cannot be selected, the game executable is missing or has no section digest` | Check `title.game_root` and `title.entry`. |
| `variant asia cannot load, variant global was selected earlier in this run, ...` | Request a [reload](../app/app-lifecycle.md#reload) before you load the files of another release. |
