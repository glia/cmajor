# Builds of the browser compiler

Releases tagged `browser-compiler-<version>` hold the Cmajor compiler for
browsers (`tools/wasm_compiler`), built from the commit of `main` that
`<version>` names (`git describe --tags`). Each release says which commit,
and how it was built.

The tags are on this branch, which shares no history with `main`, because
Cmajor takes its version from `git describe --tags`: a tag on a commit of
`main` would become the version of every build made after it.
