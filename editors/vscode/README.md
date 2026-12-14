# rivr for Visual Studio Code

An old-school extension, with no language server: a TextMate grammar, snippets,
`tasks.json` problem matchers and four commands that call the rivr compiler.

## Install

From a copy of this repository:

```sh
ln -s "$PWD/editors/vscode" ~/.vscode/extensions/rivr
```

Restart VS Code. Or build a `.vsix` and install it:

```sh
npx --yes @vscode/vsce package --allow-missing-repository
code --install-extension rivr-0.1.0.vsix
```

## Features

- Syntax highlighting for `.rv` files: keywords, primitive types, builtins,
  struct/union/enum and `fn` names, labels, numbers, strings, comments.
- 4-space indentation, bracket matching and comment continuation.
- Snippets: `fn`, `pubfn`, `struct`, `enum`, `flagsenum`, `for`, `while`,
  `switch`, `import`, `defer`, `main` and more.
- Commands (editor title and command palette):
  - **rivr: Build File** compiles the active file, errors and warnings go to
    the Problems panel.
  - **rivr: Build and Run File** compiles and runs it in the terminal.
  - **rivr: Compile and Run File in Memory (JIT)** runs `rivr --jit`.
  - **rivr: Format Document** runs `rivr --format`.
- Format on save: enable `editor.formatOnSave`.

## Settings

| Setting | Default | Meaning |
|---------|---------|---------|
| `rivr.compiler` | `""` | Compiler path. Empty: `build/rivr` of the workspace, else `rivr` from `PATH`. |
| `rivr.optimization` | `-O2` | Optimization level. |
| `rivr.target` | `""` | Target architecture, for example `arm64`. |
| `rivr.cpu` | `""` | CPU model and extensions, for example `x86-64-v3` or `+avx2`. |
| `rivr.flags` | `[]` | More compiler options. |
| `rivr.outputDirectory` | `""` | Directory of the built programs. Empty: next to the source. |

## Tasks

The contributed `$rivr` problem matcher parses rivr's diagnostics:

```json
{
    "version": "2.0.0",
    "tasks": [
        {
            "label": "rivr build",
            "type": "shell",
            "command": "rivr",
            "args": ["-O2", "${file}", "-o", "${fileDirname}/${fileBasenameNoExtension}"],
            "problemMatcher": ["$rivr", "$rivr-nofile"]
        }
    ]
}
```
