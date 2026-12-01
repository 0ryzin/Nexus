module nexus

go 1.24

require (
	github.com/jchv/go-webview2 v0.0.0-20260205173254-56598839c808
	github.com/nwaples/rardecode/v2 v2.0.0-vendored
	github.com/ulikunitz/xz v0.0.0-vendored
	golang.org/x/sys v0.30.0
)

require github.com/jchv/go-winloader v0.0.0-20250406163304-c1995be93bd1 // indirect

replace golang.org/x/sys => github.com/golang/sys v0.30.0
replace github.com/jchv/go-webview2 => ./third_party/go-webview2

// vendored from GitHub (third_party/README.md): RAR and 7z (LZMA) support for mod archives
replace github.com/nwaples/rardecode/v2 => ./third_party/rardecode

replace github.com/ulikunitz/xz => ./third_party/xz
