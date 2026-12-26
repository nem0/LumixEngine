# Evox for VS Code

Syntax highlighting, errors as you type, go to definition, autocomplete, parameter hints and formatting.

## Setup

Install the one dependency:

```
cd external/evox/editors/vscode
npm install
```

Then either try it in a new window, from the repository root:

```
code --extensionDevelopmentPath=%CD%\external\evox\editors\vscode .
```

or install it for good, with a junction in the extensions directory, and restart VS Code:

```
mklink /J "%USERPROFILE%\.vscode\extensions\lumix.evox-0.1.0" external\evox\editors\vscode
```

The server is `evoxc lsp`. It runs from a copy of `evoxc.exe`, so `build.bat` can replace the original while VS Code is open. Run `Evox: Restart Language Server` to pick up the new one.

## Settings

| Setting | Meaning |
| --- | --- |
| `evox.compilerPath` | `evoxc.exe` to run. Default: `external/evox/bin/evoxc.exe`. |
| `evox.importDir` | Root of ordinary imports. Default: for each file, the directory above it that resolves the most of its imports. |
| `evox.coreDir` | Directory containing `core/`. Default: `data/scripts`. |
| `evox.pluginsDir` | Root of `<plugin>:<name>` imports. |

## Limits

- Only the first error of a file is reported.
- A template that is never instantiated is not type-checked.
- No hover.
- Completion and parameter hints need the rest of the file to parse, apart from the statement at the cursor.
- No completion for `.Member` without the enum name, or after `::`.
- Inside a template, members of values that depend on its parameters are not completed.
- After a syntax error or a missing import, go to definition does not work until it is fixed.
- Formatting is that of `evoxc fmt`.
