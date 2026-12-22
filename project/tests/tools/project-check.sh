#!/usr/bin/env bash
# `typec --check` on project folders and on relative entry paths (tools/project-check/):
#   - a folder resolves to its module.json entry, like `typec <dir>` and `-c`;
#   - a bare relative path finds module.json in the current folder or above it (TCE01010 fires);
#   - an import the loader reported gets no second error (TCE01002);
#   - a test folder written "tests/" still classifies test files;
#   - imports look in the places of spec 2.1.2, and report its import.* and module.* errors;
#   - typec-dev check, check-mt and codegen take a folder too (typec-dev sits beside typec);
#   - main(args: string[]) receives the arguments through typec, typec --run and typev;
#   - running or compiling an entry file without main is TCE05039, checking it is not.
# Every case runs with the parallel loader and again with TYPEC_THREADS=1 (the serial loader).
#   TYPEC=project/build/bin/typec bash project/tests/tools/project-check.sh   (TYPEC may be relative)
set -u
here=$(cd "$(dirname "$0")" && pwd)
typec=${TYPEC:-$here/../../build/bin/typec}
[ -x "$typec" ] || { echo "project-check: no typec at $typec"; exit 2; }
typec=$(cd "$(dirname "$typec")" && pwd)/$(basename "$typec")     # the cases run in other folders
dev=$(dirname "$typec")/typec-dev
[ -x "$dev" ] || { echo "project-check: no typec-dev beside $typec"; exit 2; }
typev=$(dirname "$typec")/typev
[ -x "$typev" ] || { echo "project-check: no typev beside $typec"; exit 2; }
fx=$here/project-check
[ -f "$fx/bad/module.json" ] || { echo "project-check: no fixtures at $fx"; exit 2; }

pass=0; fail=0
# expect <name> <dir to run in> <want exit> <must match> <must not match> -- [dev|vm] <typec args>
# (`dev` runs typec-dev instead of typec, `vm` runs typev)
expect() {
    local name=$1 dir=$2 want=$3 has=$4 hasnot=$5; shift 6
    local bin=$typec
    if [ "$1" = dev ]; then bin=$dev; shift; fi
    if [ "$1" = vm ]; then bin=$typev; shift; fi
    for threads in "" 1; do
        local out rc
        out=$(cd "$dir" && TYPEC_THREADS=$threads timeout 60 "$bin" "$@" 2>&1); rc=$?
        local why=""
        [ "$rc" = "$want" ] || why="exit $rc, wanted $want"
        [ -z "$has" ] || echo "$out" | grep -q -- "$has" || why="${why:+$why; }no '$has'"
        [ -z "$hasnot" ] || ! echo "$out" | grep -q -- "$hasnot" || why="${why:+$why; }has '$hasnot'"
        if [ -z "$why" ]; then pass=$((pass+1))
        else fail=$((fail+1)); echo "  FAIL $name${threads:+ (TYPEC_THREADS=1)}: $why"; echo "$out" | head -4 | sed 's/^/       /'; fi
    done
}

expect "suffix star" "$fx" 0 "flow-style.tc:2:8: TCW05800" "" -- --check flow-style.tc
expect "redundant star" "$fx" 0 "flow-style.tc:3:14: TCW05800: redundant" "" -- --check flow-style.tc
expect "count style warnings" "$fx" 0 "0 error(s), 3 warning(s)" "" -- --check flow-style.tc
expect "suppress style only" "$fx" 0 "TCW04800" "TCW05800" -- --no-style-warnings --check flow-style.tc
expect "count visible warnings" "$fx" 0 "0 error(s), 1 warning(s)" "" -- --no-style-warnings --check flow-style.tc
expect "style permits execution" "$fx" 42 "TCW05800" "TCE" -- flow-style.tc
expect "main receives no arguments" "$fx" 10 "" "VALIDATION" -- main-args.tc
expect "main receives the arguments" "$fx" 13 "" "VALIDATION" -- main-args.tc one "two words" $'\xff'
expect "run without main" "$fx" 65 "no-main.tc:1:1: TCE05039" "" -- no-main.tc
expect "compile without main" "$fx" 65 "TCE05039" "" -- -c no-main.tc -o /dev/null
expect "check a file without main" "$fx" 0 "check: 0 error(s)" "TCE05039" -- --check no-main.tc
expect "type errors before a missing main" "$fx" 65 "TCE30001" "TCE05039" -- no-main-type-error.tc
expect "an imported module may declare main" "$fx" 5 "" "TCE05014" -- mainmods
argbc=$(mktemp -d)
expect "bound failure in check" "$here/../checker" 65 "1 error(s), 0 warning(s)" "instance '" -- --check generic-invalid-new.tc
expect "bound failure in compile" "$here/../checker" 65 "0 parse + 1 check error(s)" "instance '" -- -c generic-invalid-new.tc -o "$argbc/invalid.tvbc"
expect "deferred result diagnostics in check" "$here/../checker" 65 "17 error(s), 0 warning(s)" "TCE900" -- --check deferred-overload-results.tc
expect "deferred result diagnostics in compile" "$here/../checker" 65 "0 parse + 17 check error(s)" "TCE900" -- -c deferred-overload-results.tc -o "$argbc/deferred.tvbc"
expect "initializer diagnostics in check" "$here/../checker" 65 "13 error(s), 0 warning(s)" "TCE900" -- --check deferred-overload-initializers.tc
expect "initializer diagnostics in compile" "$here/../checker" 65 "0 parse + 13 check error(s)" "TCE900" -- -c deferred-overload-initializers.tc -o "$argbc/initializers.tvbc"
expect "nested imported overloads check" "$fx/deferred" 0 "0 error(s), 0 warning(s)" "TCE900" -- --check main.tc
expect "nested imported overloads compile" "$fx/deferred" 0 "" "TCE900" -- -c main.tc -o "$argbc/local.tvbc"
expect "nested imported overloads run" "$fx/deferred" 42 "" "TCE900" -- vm "$argbc/local.tvbc"
expect "compile main with arguments" "$fx" 0 "" "VALIDATION" -- -c main-args.tc -o "$argbc/main-args.tvbc"
expect "main receives the arguments from bytecode" "$fx" 13 "" "" -- --run "$argbc/main-args.tvbc" one "two words" $'\xff'
expect "main receives the arguments under typev" "$fx" 13 "exit code 13" "" -- vm "$argbc/main-args.tvbc" one "two words" $'\xff'
expect "typev passes no arguments" "$fx" 10 "exit code 10" "" -- vm "$argbc/main-args.tvbc"
rm -rf "$argbc"
expect "permissions still checked" "$here/../checker" 65 "TCE30002" "TCW05800" -- --no-style-warnings --check permissions-flow-mark-style.tc
expect "multiplication spacing" "$here/../checker" 65 "TCE12006" "TCW05800" -- --no-style-warnings --check permissions-operator-spacing.tc

expect "folder with a type error"   "$fx"       65 "TCE30001"            "0 error(s)" -- --check bad
while IFS= read -r source; do
    expect "$source" "$here/../.." 0 "check: 0 error(s)" "" -- --check "$source"
done < <(cd "$here/../.." && find stdlib/src stdlib/tests -name '*.tc' -type f | sort)
expect "stdlib entry" "$here/../.." 0 "check: 0 error(s)" "" -- --check stdlib
expect "stdlib suites" "$here/../../stdlib" 0 "0 failed" "" -- test
expect "continue after failure" "$fx" 1 "1 passed, 2 failed" "" -- test runner
expect "missing suite entry" "$fx/runner" 1 "test suite must define fn main" "" -- test
expect "no test directory" "$fx/good" 64 "configure an existing test directory" "" -- test
expect "no test suites" "$fx/tdep" 1 "no .* suites" "" -- test
expect "folder with a trailing /"   "$fx"       65 "TCE30001"            ""           -- --check bad/
expect "clean folder"               "$fx"       0  "check: 0 error(s)" ""           -- --check good
expect "current folder as '.'"      "$fx/good"  0  "check: 0 error(s)" ""           -- --check .
expect "missing path"               "$fx"       65 "no such file"      ""           -- --check nothere
expect "folder without module.json" "$fx/bad"   65 "no readable module.json" ""     -- --check src
expect "bare relative entry"        "$fx/tdep"  65 "TCE01010"            "TCE01002"     -- --check src/main.tc
expect "'./' relative entry"        "$fx/tdep"  65 "TCE01010"            "TCE01002"     -- --check ./src/main.tc
expect "folder entry"               "$fx/tdep"  65 "TCE01010"            "TCE01002"     -- --check .
expect "test file, bare relative"   "$fx/tdep"  65 "cannot resolve module 'moon.mock'" "TCE33[03]" -- --check tests/spec.tc
expect "entry run inside src/"      "$fx/tdep/src"   65 "TCE01010"       "TCE01002"     -- --check main.tc
expect "test file run inside tests/" "$fx/tdep/tests" 65 "cannot resolve module 'moon.mock'" "TCE33[03]" -- --check spec.tc
expect "\"test\": \"tests/\", source"  "$fx/tslash" 65 "TCE01010"          "TCE01002"     -- --check src/main.tc
expect "\"test\": \"tests/\", test file" "$fx/tslash" 65 "cannot resolve module 'moon.mock'" "TCE33[03]" -- --check tests/spec.tc
expect "lookup, every place"        "$fx"       0  "check: 0 error(s)" ""           -- --check lookup
expect "lookup, test folder"        "$fx/lookup" 0 "check: 0 error(s)" ""           -- --check tests/sub/spec.tc
expect "two places, two files"      "$fx"       65 "TCE01012"          "TCE01002"     -- --check ambpath
expect "test folder and source root" "$fx/ambtest" 65 "TCE01012"       "TCE01002"     -- --check tests/sub/spec.tc
expect "file beside folder, b.tc"   "$fx"       65 "ambmod/src/a/b.tc:1: TCE01008" "" -- --check ambmod
expect "file beside folder, index"  "$fx"       65 "b/index.tc:1: TCE01008" ""      -- --check ambmod
expect "file beside folder, no project" "$fx"   65 "b/index.tc:1: TCE01008" ""      -- --check ambplain/main.tc
expect "std folder in source root"  "$fx"       65 "TCE01011"          ""           -- --check stdfolder
expect "std module in source root"  "$fx"       65 "TCE01011"          ""           -- --check stdfile
expect "std package scope"          "$fx"       65 "TCE01011"          ""           -- --check stdscope
expect "bare std beside std.tc"     "$fx"       65 "TCE01001"          "TCE01002"     -- --check stdbare/main.tc
expect "unknown module, its line"   "$fx"       65 "main.tc:1: TCE01001" "TCE01002"   -- --check unknown
expect "package name"               "$fx"       65 "must be an identifier" ""       -- --check badname
expect "'local let'"                "$fx/badpath" 65 "written after 'let'" "" -- --check legacylet.tc
for bad in digit dots segment symbol unicode nodelimiter trailingdot; do
    expect "path spelling, $bad"    "$fx/badpath" 65 "parse error\\|error" "0 error(s)" -- --check $bad.tc
done
expect "dependency, default deps"   "$fx"       0  "check: 0 error(s)" ""           -- --check dep
expect "dependency, other folder"   "/"         0  "check: 0 error(s)" ""           -- --check "$fx/dep"
expect "dependency, relative deps"  "$fx/depvendor/src" 0 "check: 0 error(s)" ""    -- --check ..
abs=$(mktemp -d)
cp -R "$fx/depvendor/vendor" "$abs/installed"
cp -R "$fx/depvendor/src" "$abs/src"
printf '{ "name": "check/abs", "source": "src", "deps": "%s/installed", "dependencies": { "acme/json": "1" } }\n' "$abs" > "$abs/module.json"
expect "dependency, absolute deps"  "/"         0  "check: 0 error(s)" ""           -- --check "$abs/src/main.tc"
rm -rf "$abs"
expect "undeclared package on disk" "$fx"       65 "main.tc:1: TCE01009" "TCE01002"   -- --check depundecl
expect "a dependency's own manifest" "$fx"      65 "bad/index.tc:1: TCE01009" "TCE01002" -- --check depinner
expect "test dependency, source"    "$fx"       65 "TCE01010"          "TCE01002"     -- --check deptest
expect "test dependency, test file" "$fx/deptest" 0 "check: 0 error(s)" ""          -- --check tests/spec.tc
expect "dependency and source folder" "$fx"     65 "TCE01012"          "TCE01002"     -- --check depamb
expect "owner intrinsics, project file" "$fx"  65 "ownerintr/src/concurrent/shared.tc:6:[0-9]*: TCE09011" "" -- --check ownerintr
expect "owner intrinsics, closeOnDrop" "$fx"   65 "ownerintr/src/concurrent/shared.tc:9:[0-9]*: TCE09011" "" -- --check ownerintr
expect "project file named like std primitives" "$fx" 65 "stdnames/src/main.tc:8:[0-9]*: TCE09008" "" -- --check stdnames
expect "project file named like std shared" "$fx" 65 "stdnames/src/main.tc:13:[0-9]*: TCE34011" "" -- --check stdnames
expect "star import, a type of another module" "$fx" 65 "starimport/src/main.tc:5:[0-9]*: TCE03006" "main.tc:[1-4]:" -- --check starimport
expect "star import, a function of another module" "$fx" 65 "starimport/src/main.tc:6:[0-9]*: TCE001" "" -- --check starimport
expect "star import, nothing else refused" "$fx" 65 "check: 2 error(s)" "" -- --check starimport
expect "prototype parameter of its own file" "$fx" 65 "protoscope/src/main.tc:10:[0-9]*: TCE30001" "main.tc:9:" -- --check protoscope
expect "prototype per file, nothing else refused" "$fx" 65 "check: 1 error(s)" "TCE08002" -- --check protoscope
expect "another file's function alias" "$fx" 65 "importreach/src/main.tc:3:[0-9]*: TCE001" "" -- --check importreach
expect "another file's constant alias" "$fx" 65 "importreach/src/main.tc:4:[0-9]*: TCE001" "" -- --check importreach
expect "another file's namespace alias" "$fx" 65 "importreach/src/main.tc:5:[0-9]*: TCE001" "" -- --check importreach
expect "nested namespace of a namespace not imported" "$fx" 65 "importreach/src/main.tc:6:[0-9]*: TCE001" "" -- --check importreach
expect "nested constant of a namespace not imported" "$fx" 65 "importreach/src/main.tc:7:[0-9]*: TCE001" "" -- --check importreach
expect "another file's nested namespace alias" "$fx" 65 "importreach/src/main.tc:8:[0-9]*: TCE001" "" -- --check importreach
expect "new of a type not imported" "$fx" 65 "importreach/src/main.tc:9:[0-9]*: TCE03006" "" -- --check importreach
expect "new through a namespace not imported" "$fx" 65 "importreach/src/main.tc:10:[0-9]*: TCE03006" "" -- --check importreach
expect "type path through a namespace not imported" "$fx" 65 "importreach/src/main.tc:11:[0-9]*: TCE03006" "" -- --check importreach
expect "import reach, the importing file is accepted" "$fx" 65 "check: 9 error(s)" "b.tc:" -- --check importreach
expect "adopted impl not imported" "$fx" 65 "importdecl/src/main.tc:2:[0-9]*: TCE03006" "" -- --check importdecl
expect "adopted impl through a namespace not imported" "$fx" 65 "importdecl/src/main.tc:3:[0-9]*: TCE03006" "" -- --check importdecl
expect "interface super through a namespace not imported" "$fx" 65 "importdecl/src/main.tc:4:[0-9]*: TCE03006" "" -- --check importdecl
expect "class interface not imported" "$fx" 65 "importdecl/src/main.tc:5:[0-9]*: TCE03006" "" -- --check importdecl
expect "function bound not imported" "$fx" 65 "importdecl/src/main.tc:6:[0-9]*: TCE03006" "" -- --check importdecl
expect "type bound not imported" "$fx" 65 "importdecl/src/main.tc:7:[0-9]*: TCE03006" "" -- --check importdecl
expect "prototype target not imported" "$fx" 65 "importdecl/src/main.tc:8:[0-9]*: TCE03006" "" -- --check importdecl
expect "impl requirement not imported" "$fx" 65 "importdecl/src/main.tc:9:[0-9]*: TCE03006" "" -- --check importdecl
expect "method bound not imported" "$fx" 65 "importdecl/src/main.tc:10:[0-9]*: TCE03006" "" -- --check importdecl
expect "constructor pattern of a variant not imported" "$fx" 65 "importdecl/src/main.tc:13:[0-9]*: TCE001" "" -- --check importdecl
expect "constructor name pattern of a variant not imported" "$fx" 65 "importdecl/src/main.tc:14:[0-9]*: TCE001" "" -- --check importdecl
expect "lambda parameter type not imported" "$fx" 65 "importdecl/src/main.tc:15:[0-9]*: TCE03006" "" -- --check importdecl
expect "lambda result type not imported" "$fx" 65 "importdecl/src/main.tc:16:[0-9]*: TCE03006" "" -- --check importdecl
expect "nested function type not imported" "$fx" 65 "importdecl/src/main.tc:17:[0-9]*: TCE03006" "" -- --check importdecl
expect "coroutine lambda type not imported" "$fx" 65 "importdecl/src/main.tc:18:[0-9]*: TCE03006" "" -- --check importdecl
expect "import reach in declarations, the importing file is accepted" "$fx" 65 "check: 15 error(s)" "b.tc:" -- --check importdecl
expect "typec-dev check, folder"    "$fx"       1  "TCE30001"            ""           -- dev check bad
expect "typec-dev check-mt, folder" "$fx"       0  "identical (serial 1 diags" ""   -- dev check-mt bad
expect "typec-dev codegen, folder"  "$fx"       0  "func main"         ""           -- dev codegen good
expect "typec-dev codegen, error"   "$fx"       1  ""                  ""           -- dev codegen bad

echo "project-check: $pass/$((pass+fail)) passed"
[ "$pass" -gt 0 ] && [ "$fail" -eq 0 ]
