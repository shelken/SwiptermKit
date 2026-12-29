#include "control/data.h"

#include "shared/directory.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <uuid/uuid.h>

static void record_path(char path[PATH_MAX], const char *kind, const char *name) {
    snprintf(path, PATH_MAX, "%s/%s/%s.plist", DARWIN_DIRECTORY_PATH, kind, name);
}

static CFMutableDictionaryRef record_read(const darwin_data *volume, const char *kind, const char *name) {
    char path[PATH_MAX];
    record_path(path, kind, name);
    DARWIN_NODE(node);
    void *bytes;
    size_t size;
    if (!darwin_data_resolve(volume, path, &node) || darwin_node_load(&node, &bytes, &size) != 0) {
        return nullptr;
    }
    CFDataRef data = CFDataCreateWithBytesNoCopy(nullptr, bytes, (CFIndex)size, kCFAllocatorNull);
    CFPropertyListRef plist =
        CFPropertyListCreateWithData(nullptr, data, kCFPropertyListMutableContainers, nullptr, nullptr);
    CFRelease(data);
    free(bytes);
    if (plist != nullptr && CFGetTypeID(plist) != CFDictionaryGetTypeID()) {
        CFRelease(plist);
        return nullptr;
    }
    return (CFMutableDictionaryRef)plist;
}

static int record_write(const darwin_data *volume, const char *kind, const char *name, CFDictionaryRef record) {
    CFDataRef data = CFPropertyListCreateData(nullptr, record, kCFPropertyListBinaryFormat_v1_0, 0, nullptr);
    char path[PATH_MAX];
    record_path(path, kind, name);
    int error = darwin_data_store(volume, path, 0600, CFDataGetBytePtr(data), (size_t)CFDataGetLength(data));
    CFRelease(data);
    return error;
}

static void record_append(CFMutableDictionaryRef record, CFStringRef key, const char *value) {
    CFTypeRef existing = CFDictionaryGetValue(record, key);
    CFMutableArrayRef values = existing != nullptr && CFGetTypeID(existing) == CFArrayGetTypeID()
                                   ? CFArrayCreateMutableCopy(nullptr, 0, existing)
                                   : CFArrayCreateMutable(nullptr, 0, &kCFTypeArrayCallBacks);
    CFStringRef string = CFStringCreateWithCString(nullptr, value, kCFStringEncodingUTF8);
    if (!CFArrayContainsValue(values, CFRangeMake(0, CFArrayGetCount(values)), string)) {
        CFArrayAppendValue(values, string);
    }
    CFDictionarySetValue(record, key, values);
    CFRelease(string);
    CFRelease(values);
}

static int user_add(const darwin_data *data, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                    const char *home, const char *shell, const char *uuid, const char *password) {
    CFMutableDictionaryRef record =
        CFDictionaryCreateMutable(nullptr, 0, &kCFTypeDictionaryKeyCallBacks, &kCFTypeDictionaryValueCallBacks);
    char number[16];
    record_append(record, CFSTR("name"), name);
    record_append(record, CFSTR("realname"), real_name);
    snprintf(number, sizeof(number), "%u", uid);
    record_append(record, CFSTR("uid"), number);
    snprintf(number, sizeof(number), "%u", primary_gid);
    record_append(record, CFSTR("gid"), number);
    record_append(record, CFSTR("home"), home);
    record_append(record, CFSTR("shell"), shell);
    record_append(record, CFSTR("generateduid"), uuid);
    record_append(record, CFSTR("passwd"), "********");
    CFDataRef hash = password == nullptr ? nullptr : shadow_hash(password);
    if (hash != nullptr) {
        CFArrayRef values = CFArrayCreate(nullptr, (const void **)&hash, 1, &kCFTypeArrayCallBacks);
        CFDictionarySetValue(record, CFSTR("ShadowHashData"), values);
        CFRelease(values);
        CFRelease(hash);
    }
    int error = password != nullptr && hash == nullptr ? EIO : record_write(data, "users", name, record);
    CFRelease(record);
    return error;
}

static int administrator_add(const darwin_data *data, const char *name, const char *uuid) {
    CFMutableDictionaryRef group = record_read(data, "groups", "admin");
    if (group == nullptr) {
        return ENOENT;
    }
    record_append(group, CFSTR("users"), name);
    record_append(group, CFSTR("groupmembers"), uuid);
    int error = record_write(data, "groups", "admin", group);
    CFRelease(group);
    return error;
}

int darwin_users_add(const darwin_data *data, const char *name, const char *real_name, uid_t uid, gid_t primary_gid,
                     const char *home, const char *shell, const char *password, bool administrator) {
    char path[PATH_MAX];
    record_path(path, "users", name);
    {
        DARWIN_NODE(node);
        if (!darwin_data_resolve(data, path, &node)) {
            return errno;
        }
        if (node.exists) {
            return EEXIST;
        }
    }
    uuid_t uuid;
    uuid_string_t uuid_text;
    uuid_generate_random(uuid);
    uuid_unparse_upper(uuid, uuid_text);
    int error = user_add(data, name, real_name, uid, primary_gid, home, shell, uuid_text, password);
    return error != 0 || !administrator ? error : administrator_add(data, name, uuid_text);
}
