#!/bin/sh
# Demo: a supplier's price list is loaded on a branch, reviewed and merged into the working
# catalog — once without conflicts and once with conflicts resolved by hand.
#
#   make demo        (or: sh demo/run.sh)
set -e
cd "$(dirname "$0")"
BIN=../build/branchdb
DB=out/db
rm -rf out
mkdir -p out

step() {
    echo
    echo "================================================================"
    echo "  $1"
    echo "================================================================"
    "$BIN" "$DB" --echo -f "$2"
}

step "1. Create the catalog"                                    01_setup.sql
step "2. December price list: reviewed on a branch, clean merge" 02_supplier_december.sql
step "3. January price list: merge with conflicts"               03_supplier_january.sql

echo
echo "Exported catalog:"
cat out/catalog_after_merge.csv
