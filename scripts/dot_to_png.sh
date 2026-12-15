
#!/usr/bin/env bash
# Usage: dot_to_png.sh [DOT_DIR]  (default: <repo>/generated/dot-files)
# Replaces all subfolders of DOT_DIR with one folder per .dot file containing the .dot and its .png.

SCRIPT_DIR=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)
DOT_DIR=$(cd "${1:-${SCRIPT_DIR}/../generated/dot-files}" && pwd)
DOT_FILES="${DOT_DIR}/*.dot"

rm -rf "$DOT_DIR/"*/

for f in $DOT_FILES; do
    q=$(basename "$f" .dot)
    mkdir "${DOT_DIR}/${q}"
    dot -Tpng "${DOT_DIR}/${q}.dot" -o "${DOT_DIR}/${q}/${q}.png"
    mv "${f}" "${DOT_DIR}/${q}/"
done

