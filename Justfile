flake := "git+file://" + justfile_directory()

default:
    @just --list

[doc("Format Nix files")]
fmt:
    nix fmt '{{flake}}' -- .

[doc("Check that no tracked code files contain comments")]
no-comments *args:
    #!/usr/bin/env bash
    set -euo pipefail
    unit_flag=-q
    [[ " {{args}} " == *" --verbose "* ]] && unit_flag=-v
    PYTHONDONTWRITEBYTECODE=1 python3 -I -m unittest discover "$unit_flag" -s '{{justfile_directory()}}/checks/no-comments'
    PYTHONDONTWRITEBYTECODE=1 python3 -I '{{justfile_directory()}}/checks/no-comments/check_no_comments.py' --root '{{justfile_directory()}}' --tracked {{args}}

[doc("Run all flake checks")]
check *args:
    nix flake check {{args}} '{{flake}}'
