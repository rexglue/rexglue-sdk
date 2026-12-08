# Log Categories and Macros

## Categories and Prefixes {#built-in-categories}

The SDK declares these log categories. Each one has a setting such as `log.categories.gpu` that sets its level, and a prefix that forms its macros, such as `REXGPU_INFO` and `REXGPU_FAIL`. In your own code, declare a category of your own and log with the `REXLOG_CAT_` macros (see [Logging](../app/logging.md#categories)). See [Writing Messages](../app/logging.md#writing-messages) for the macro forms.

| Category | Macro prefix | Messages |
|---|---|---|
| `core` | `REXLOG_` | The core library, module loading, settings and the app lifecycle |
| `system` | `REXSYS_` | Kernel objects, guest threads, guest memory and the binaries of the game, and the host threads and memory behind them |
| `filesystem` | `REXFS_` | The mount table, links and mount sources |
| `cpu` | `REXCPU_` | Function dispatch and the PPC context |
| `apu` | `REXAPU_` | Guest audio, XMA decoding and the audio driver modules |
| `hid` | `REXHID_` | Input devices and the input driver modules |
| `ui` | `REXUI_` | Windows, presenters, UI overlays and ImGui |
| `gpu` | `REXGPU_` | Xenos emulation, shader translation and the host graphics paths |
| `console` | `REXCON_` | The output of console overlay commands |
| `kernel` | Private | The xboxkrnl kernel exports, and the [debug text of the title](../runtime/kernel.md#debug-text-of-the-title) unless the title sends it to a category of its own |
| `xam` | Private | The XAM exports |
| `codegen` | Private | Recompiler analysis and code generation |
| `rexglue` | Private | The `rexglue` command line tool |

### Macro Prefixes {#category-prefixes}

A private prefix is declared in a header under `src` and is not available to project code.

The failure macros of `core` are `REX_FAIL`, `REX_FATAL` and `REX_CHECK`, without `LOG` in the name. Every other public prefix forms them like `REXGPU_FAIL`, `REXGPU_FATAL` and `REXGPU_CHECK`.
