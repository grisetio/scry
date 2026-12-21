{
  pkgs,
  src,
}:
pkgs.runCommand "no-comments-check" {
  nativeBuildInputs = [
    pkgs.python3
  ];
} ''
  cp ${./check_no_comments.py} check_no_comments.py
  cp ${./test_no_comments.py} test_no_comments.py
  PYTHONDONTWRITEBYTECODE=1 python3 -m unittest -q test_no_comments
  PYTHONDONTWRITEBYTECODE=1 python3 check_no_comments.py --root ${src}
  touch $out
''
