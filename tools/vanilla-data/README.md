# Server compatibility metadata

Pass the path of an existing local Minecraft server installation to the built tool.

```sh
./build/plusmc-vanilla-data --jar /path/to/installed/server.jar --out data/vanilla
```

Choose a separate output directory outside the directory containing the installed jar. The reader checks this even when a path passes through a symlink.

The reader handles flat and bundled jars in memory. Its only output is `<out>/<version>/compatibility.json` with version, protocol and world compatibility information. It has no download or extraction mode. Keep the original installation in place. Never add game files to the repository or a release.

The server also needs separate protocol tables in `clientconfig/registries/*.txt` and `clientconfig/tags.bin` for joins. This command does not generate those tables. See [the resource rule](../../NOTICE.md#mojang-data).
