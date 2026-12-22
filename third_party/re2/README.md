# RE2

Google's regular expression library, the last line without the abseil dependency.

* Source: `third_party/re2` of DuckDB, commit `88aa81c6b1b851c538145e6431ea766a6e0ef435` (after v0.3.1).
* Local change: the namespace `duckdb_re2` is renamed to `bumblebee_re2`, so that a process that also
  links DuckDB or another RE2 never mixes the two.
* Left out, since nothing here uses them: `filtered_re2`, `prefilter`, `prefilter_tree`, `set`,
  `mimics_pcre` and the CMake file. The sources are compiled into `bumblebee_lib`.

RE2 includes its own headers as `re2/...` and `util/...`. The top `CMakeLists.txt` gives that include
path only to these sources and to `src/type/regexp_replacer.cpp`, the one file that uses RE2.
