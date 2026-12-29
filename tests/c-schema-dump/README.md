# Embedded schema catalog cross-check

`schema_dump.c` uses only the public C API (`sedsnet.h`) to print every
endpoint and data type definition a library knows (protocol identities plus
the names listed in a names file) and the hex of every frame a router with a
fixed clock transmits for a discovery announcement (which carries the schema
advertisement) and in answer to a peer's schema request. Linked against
upstream's embedded library and this port's, built from the same schema, the
two outputs must be identical byte for byte.

```sh
S=/path/to/scratch; SCHEMA=$PWD/telemetry_config.test.json

# The port, embedded feature set, schema compiled into flash.
cmake -S . -B build/emb -G Ninja -DSEDSNET_EMBEDDED_BUILD=ON -DSEDSNET_EMBEDDED_SCHEMA_PATH=$SCHEMA
cmake --build build/emb --target sedsnet

# Upstream (scratch copy of commit 6b8f12a), `--no-default-features
# --features embedded`. That feature set is no_std, so on a host it is linked
# into a staticlib through a one-line std wrapper crate that depends on it
# (set the scratch copy's crate-type to ["rlib"] so Cargo does not also try
# to link it as a no_std staticlib):
#   [lib] crate-type = ["staticlib"]
#   [dependencies] SEDSnet = { path = "<scratch copy>", default-features = false, features = ["embedded"] }
#   src/lib.rs: extern crate sedsnet;
SEDSNET_EMBEDDED_SCHEMA_PATH=$SCHEMA cargo build --release   # in the wrapper crate

python3 tests/c-schema-dump/names_from_schema.py $SCHEMA $S/names.txt
cc -std=c11 -IC-Headers tests/c-schema-dump/schema_dump.c build/emb/libsedsnet.a -lc++ -o $S/dump_cpp
cc -std=c11 -IC-Headers tests/c-schema-dump/schema_dump.c <wrapper>/target/release/libembwrap.a -o $S/dump_rust
$S/dump_cpp $S/names.txt > $S/cpp.txt; $S/dump_rust $S/names.txt > $S/rust.txt
cmp $S/cpp.txt $S/rust.txt
```

(Use `-lstdc++` instead of `-lc++` with libstdc++ toolchains.)
