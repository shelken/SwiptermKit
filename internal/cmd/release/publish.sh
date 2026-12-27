#!/usr/bin/env bash
set -euo pipefail

if [[ -n $(git status --porcelain) ]]; then
  echo "Commit changes before releasing SwiptermKit" >&2
  exit 1
fi

commit=$(git rev-parse HEAD)
short=$(git rev-parse --short HEAD)
mkdir -p build
stage=$(mktemp -d "$PWD/build/release.XXXXXX")
trap 'rm -rf "$stage"' EXIT

if [[ -z ${GUEST_TAG:-} ]]; then
  make --no-print-directory resolve_release > "$stage/release.env"
  source "$stage/release.env"
fi

if [[ ${GUEST_EXISTS:-false} == false ]]; then
  if [[ $(uname -s)-$(uname -m) == Linux-aarch64 ]]; then
    go run ./internal/cmd/build_guest
  else
    CGO_ENABLED=0 GOOS=linux GOARCH=arm64 go build -o build/build_guest ./internal/cmd/build_guest
    docker run --rm --platform linux/arm64 -w /src \
      -v "$PWD/Guest:/src/Guest" -v "$PWD/build:/src/build" \
      -v swipterm-guest:/root/.cache/swipterm-guest ubuntu:24.04 bash -ec '
        apt-get update -qq
        apt-get install -y --no-install-recommends ca-certificates gcc libc6-dev clang make xz-utils
        ./build/build_guest
      '
  fi
  gh release create "$GUEST_TAG" build/initramfs.cpio.gz --target "$commit" \
    --title "$GUEST_TAG" --notes "initramfs $short" --prerelease
fi

if [[ $1 == release_guest ]]; then
  exit 0
fi

sources=Frameworks/Sources/LibSwipterm
bindings=$sources/Bindings.swift
mkdir -p "$stage/$sources"
if [[ $BINARY_EXISTS == true ]]; then
  gh release download "$BINARY_TAG" --pattern '*.xcframework.zip' --dir build --clobber
  gh release download "$BINARY_TAG" --pattern Bindings.swift --dir "$stage/$sources"
else
  if [[ $GUEST_EXISTS == true ]]; then
    gh release download "$GUEST_TAG" --pattern initramfs.cpio.gz --dir build --clobber
  fi
  go run ./internal/cmd/build_libswipterm -archive
  gh release create "$BINARY_TAG" "$bindings" build/CLibSwipterm.xcframework.zip \
    build/LibSwiptermKernel.xcframework.zip build/LibSwiptermDarwin.xcframework.zip \
    build/LibSwiptermDarwinWorker.xcframework.zip --target "$commit" \
    --title "$BINARY_TAG" --notes "LibSwipterm $short" --prerelease
  cp "$bindings" "$stage/$bindings"
fi

repository=${GITHUB_REPOSITORY:-$(gh repo view --json nameWithOwner --jq .nameWithOwner)}
go run ./internal/cmd/release manifest -repository "$repository" -binary-tag "$BINARY_TAG" -output "$stage/Package.swift"

export GIT_INDEX_FILE="$stage/index"
git read-tree "$commit"
# SwiftPM clones the submodules of a package along with it.
git config --file .gitmodules --get-regexp '\.path$' | cut -d ' ' -f 2 | xargs git rm --quiet --cached .gitmodules
git --work-tree="$stage" add --force Package.swift "$bindings"
git diff --cached -- Package.swift
tree=$(git write-tree)
package=$(git commit-tree "$tree" -p "$commit" -m "Release SwiptermKit $VERSION")
git tag "$VERSION" "$package"
git push origin "refs/tags/$VERSION"
gh release create "$VERSION" --verify-tag --title "$VERSION" --notes "SwiptermKit $VERSION ($BINARY_TAG)"
