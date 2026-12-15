# Local packages

Alloy resolves dependencies offline from directories in a checkout.
Try the [three-package example](../examples/packages/app/main.alloy).

```sh
build/alloyc package --locked examples/packages/app
build/alloyc test examples/packages/app/main.alloy
```

Each package has an `alloy.json` manifest. Use an Alloy identifier for the
name, an exact numeric version and a relative entry path inside the package.

```json
{
  "name": "monitor",
  "version": "0.1.0",
  "entry": "main.alloy",
  "dependencies": {
    "sensor": { "path": "../sensor", "version": "1.0.0" }
  }
}
```

Write `#import "@sensor";` to import the dependency's entry file. A path
after the `@`, as in `@std/vector.alloy`, names a file of the standard library
instead. The
compiler searches up from the compilation entry file for the manifest.
Each package can use names it declares directly. In the example, sensor
imports units. The application must declare units separately to use
`@units`. Imports share the usual declaration namespace and canonical
files are compiled once. Existing relative imports still work.

Run `alloyc package` in the package directory to resolve the entire graph
and write `alloy.lock`. Commit it with the manifests. Resolution rejects
cycles, conflicting source directories for one name, and version or name
mismatches. A failed resolution preserves the previous lockfile.
`alloyc package --locked` requires a matching lockfile without updating it.
Compiling a package import checks an existing root lockfile, and also
works before the first lockfile is created.

The lock records relative directories, exact versions and SHA-256 hashes
of manifest bytes. Source edits remain live. Use source control to pin
the local code itself. There is no registry, download or version range
solver. The compiler, project builds and language server share the resolver.
