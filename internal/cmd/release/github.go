package main

import (
	"encoding/json"
	"errors"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"

	"github.com/sagernet/sing/common"
	E "github.com/sagernet/sing/common/exceptions"
	"github.com/swipt-automation/SwiptermKit/internal/artifact"
	"github.com/swipt-automation/SwiptermKit/internal/tool"
)

const releasePath = "build/release"

type artifactRelease struct {
	artifact.Artifact
	title string
	files []string
}

var (
	guestRelease  = artifactRelease{artifact.Guest, "initramfs", []string{"initramfs.cpio.gz"}}
	binaryRelease = artifactRelease{artifact.Binary, "LibSwipterm", append([]string{"Bindings.swift"}, common.Map(frameworkNames, func(name string) string {
		return name + ".xcframework.zip"
	})...)}
)

type release struct {
	IsDraft bool
	Assets  []asset
}

type asset struct {
	Name   string
	State  string
	Size   int64
	Digest string
}

func getRelease(tag string) (*release, error) {
	data, err := exec.Command("gh", "release", "view", tag, "--json", "isDraft,assets").Output()
	if err != nil {
		if exitError, ok := errors.AsType[*exec.ExitError](err); ok {
			message := strings.TrimSpace(string(exitError.Stderr))
			if message == "release not found" {
				return nil, nil
			}
			return nil, E.Cause(err, "gh release view ", tag, ": ", message)
		}
		return nil, err
	}
	var result release
	err = json.Unmarshal(data, &result)
	if err != nil {
		return nil, err
	}
	return &result, nil
}

func (r *release) asset(name string) asset {
	if r == nil {
		return asset{}
	}
	return common.Find(r.Assets, func(file asset) bool { return file.Name == name })
}

func (a asset) uploaded() bool {
	return a.State == "uploaded" && a.Size > 0
}

func (r *release) complete(names []string) bool {
	return common.All(names, func(name string) bool { return r.asset(name).uploaded() })
}

func (item artifactRelease) upload(tag string, commit string) (*release, error) {
	current, err := getRelease(tag)
	if err != nil {
		return nil, err
	}
	missing := common.Filter(item.files, func(name string) bool { return !current.asset(name).uploaded() })
	for _, name := range missing {
		path := filepath.Join(releasePath, tag, name)
		info, err := os.Stat(path)
		if err != nil {
			return nil, err
		}
		if info.Size() == 0 {
			return nil, E.New("empty release asset: ", path)
		}
	}
	if current == nil {
		err = tool.Run(exec.Command("gh", "release", "create", tag, "--draft", "--prerelease", "--target", commit,
			"--title", tag, "--notes", item.title+" "+commit[:7]))
		if err != nil {
			return nil, err
		}
	}
	for _, name := range missing {
		fmt.Println("Uploading", tag, name)
		args := []string{"release", "upload", tag, filepath.Join(releasePath, tag, name)}
		if current.asset(name).Name != "" {
			args = append(args, "--clobber")
		}
		err = tool.Run(exec.Command("gh", args...))
		if err != nil {
			return nil, err
		}
	}
	if len(missing) > 0 {
		current, err = getRelease(tag)
		if err != nil {
			return nil, err
		}
		if !current.complete(item.files) {
			return nil, E.New("incomplete release: ", tag)
		}
	}
	if current.IsDraft {
		err = tool.Run(exec.Command("gh", "release", "edit", tag, "--draft=false", "--prerelease"))
		if err != nil {
			return nil, err
		}
	}
	return current, nil
}

func (a asset) localFile(tag string, digest string) (string, string, error) {
	downloads := filepath.Join(releasePath, "downloads")
	if digest != "" {
		for _, dir := range []string{filepath.Join(releasePath, tag), downloads} {
			path := filepath.Join(dir, a.Name)
			if local, err := checksum(path); err == nil && local == digest {
				return path, digest, nil
			}
		}
	}
	err := tool.Run(exec.Command("gh", "release", "download", tag, "--pattern", a.Name, "--dir", downloads, "--clobber"))
	if err != nil {
		return "", "", err
	}
	path := filepath.Join(downloads, a.Name)
	local, err := checksum(path)
	if err != nil {
		return "", "", err
	}
	if digest != "" && local != digest {
		return "", "", E.New("checksum mismatch: ", path)
	}
	return path, local, nil
}

func upload(arguments []string) error {
	if len(arguments) < 1 || len(arguments) > 2 {
		return errUsage
	}
	commit, err := tool.Output(exec.Command("git", "rev-parse", "HEAD"))
	if err != nil {
		return err
	}
	_, err = guestRelease.upload(arguments[0], commit)
	if err != nil || len(arguments) == 1 {
		return err
	}

	tag := arguments[1]
	binary, err := binaryRelease.upload(tag, commit)
	if err != nil {
		return err
	}
	repository := os.Getenv("GITHUB_REPOSITORY")
	if repository == "" {
		repository, err = tool.Output(exec.Command("gh", "repo", "view", "--json", "nameWithOwner", "--jq", ".nameWithOwner"))
		if err != nil {
			return err
		}
	}
	checksums := make(map[string]string)
	for _, name := range binaryRelease.files {
		file := binary.asset(name)
		digest, ok := strings.CutPrefix(file.Digest, "sha256:")
		if !ok {
			digest = ""
		}
		if name != "Bindings.swift" && digest != "" {
			checksums[name] = digest
			continue
		}
		path, local, err := file.localFile(tag, digest)
		if err != nil {
			return err
		}
		if name == "Bindings.swift" {
			err = tool.CopyFile(path, filepath.Join(releasePath, "Frameworks/Sources/LibSwipterm", name), 0o644)
			if err != nil {
				return err
			}
		} else {
			checksums[name] = local
		}
	}
	return writeManifest(repository, tag, filepath.Join(releasePath, manifestPath), checksums)
}

func publish(arguments []string) error {
	if len(arguments) != 2 {
		return errUsage
	}
	version, tag := arguments[0], arguments[1]
	current, err := getRelease(version)
	if err != nil {
		return err
	}
	if current == nil {
		return tool.Run(exec.Command("gh", "release", "create", version, "--verify-tag", "--title", version, "--notes", "SwiptermKit "+version+" ("+tag+")"))
	}
	if current.IsDraft {
		return tool.Run(exec.Command("gh", "release", "edit", version, "--verify-tag", "--draft=false"))
	}
	return nil
}
