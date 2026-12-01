# Third-party Go code kept in this repository

| Folder | Upstream | Commit | Licence | Used for |
| --- | --- | --- | --- | --- |
| go-webview2 | github.com/jchv/go-webview2 | (see its folder) | MIT | Windows WebView2 window |
| rardecode | github.com/nwaples/rardecode (v2) | f557bc97578a96c9196330d7ba642a8599a2ebd6 | BSD-2-Clause | RAR mod archives (modarchive.go) |
| xz | github.com/ulikunitz/xz | b261d48f4cca530f71d395e51e33cb73688bb690 | BSD-3-Clause | LZMA/LZMA2 for 7z mod archives (modarchive.go) |

Copied from GitHub without their tests, examples and command-line tools (the module proxy is not
reachable from the development environment); `go.mod` points at these folders with `replace`.
