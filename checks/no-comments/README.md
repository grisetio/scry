# Zero-Comments Check

Code files in this repository must not contain comments. Put intent, constraints, trade-offs, and navigation in adjacent `README.md` files instead.

## How It Works

`check_no_comments.py` scans every code file with language-aware lexers (Python stdlib only) so string literals, URLs, multiline strings, regular expressions, C preprocessor directives, Rust attributes, and line-1 shebangs are never misclassified as comments, while comments in the host language are rejected. Each lexer inspects the host language only, so comments embedded inside string literals and heredocs are not detected automatically.

### Supported Languages

- Python (`.py`, extensionless `#!/...python`): `tokenize.COMMENT`, ignoring line-1 `#!`.
- Nix (`.nix`): `#` and `/* ... */`, respecting `"..."`, `''...''` escapes (`''$`, `'''`, `''\`, `$$`), and nested `${...}` interpolations.
- Shell (`.sh`, extensionless `#!/...sh`/`bash`/`zsh`): `#` at shell word boundaries, respecting `'...'`, `"..."`, `$'...'`, `\#`, `${...}`, `$((...))`, heredocs (`<<EOF`, `<<'EOF'`, `<<-EOF`), command substitutions, and line-1 `#!`.
- Rust (`.rs`): `//` (including `///`, `//!`) and nested `/* ... */`, respecting strings, byte/C strings, raw strings (`r#"..."#`, `br#"..."#`, `cr#"..."#`), char literals vs lifetimes, and attributes (`#[...]`, `#![...]`).
- C / Objective-C (`.c`, `.h`, `.m`): `//` and `/* ... */`, respecting strings, Objective-C `@"..."`, char literals, and preprocessor directives.
- Lua (`.lua`): `--` and `--[=[...]=]`, respecting short strings and long-bracket strings `[=[...]=]`.
- JavaScript (`.js`, `.mjs`): `//` and `/* ... */`, respecting strings, template literals with `${...}`, and regex literals.
- HCL / OpenTofu (`.tf`, `.hcl`): `#`, `//`, and `/* ... */`, respecting `"..."`, `${...}`/`%{...}`, and heredocs.
- Emacs Lisp (`.el`): `;`, respecting strings and character literals (`?;`, `?\;`).
- Kanata (`.kbd`): `;;` and `#| ... |#`, keeping bare `;` key names intact.
- YAML (`.yaml`, `.yml`, `.winget`): `#` at start-of-line or after whitespace, respecting quoted scalars (opened only at scalar boundaries) and block scalars (`|`, `>`).
- TOML (`.toml`): `#`, respecting basic, literal, and multiline strings.
- Makefile (`Makefile`): Make `#` comments (respecting `\#`) and shell comments in recipe lines.
- Justfile (`Justfile`): `#` comments outside strings and inside recipes, keeping recipe-body first-line `#!` shebangs and `[doc("...")]` attributes intact.

### Exemptions

- `secrets/*.yaml` and any YAML file containing SOPS encryption metadata (`sops:` + `ENC[AES256_GCM,...`). `secrets/*.yaml` is excluded by path and never opened.
- Generated lockfiles and non-code assets: `.terraform.lock.hcl`, `*.lock`, `*.sum`, `*.mod`, `*.md`, `*.txt`, `*.html`, `*.json`, `*.patch`, `*.pem`, images, `.gitignore`, `.gitattributes`, `LICENSE*`, and `**/fixtures/**`.

## Running

```sh
just no-comments
just no-comments --verbose
nix build --no-link "git+file://$(pwd)#checks.aarch64-darwin.no-comments"
```
