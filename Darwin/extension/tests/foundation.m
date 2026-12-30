// Behavioral Foundation filesystem tests running inside a container.
#import <Foundation/Foundation.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define CHECK(...)                                                                                                     \
    do {                                                                                                               \
        if (!(__VA_ARGS__)) {                                                                                          \
            fprintf(stderr, "%s:%d: %s\n", __func__, __LINE__, #__VA_ARGS__);                                          \
            _exit(99);                                                                                                 \
        }                                                                                                              \
    } while (0)

static void test_directories_and_attributes(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    // Without intermediates, missing parent fails.
    NSString *deepNoParent = [root stringByAppendingPathComponent:@"missing/sub"];
    CHECK(![fm createDirectoryAtPath:deepNoParent withIntermediateDirectories:NO attributes:nil error:&err]);
    CHECK(err != nil && [err.domain isEqualToString:NSCocoaErrorDomain]);

    // With intermediates, creates full hierarchy and succeeds idempotently.
    NSString *nested = [root stringByAppendingPathComponent:@"a/b/c"];
    err = nil;
    CHECK([fm createDirectoryAtPath:nested withIntermediateDirectories:YES attributes:nil error:&err]);
    CHECK([fm createDirectoryAtPath:nested withIntermediateDirectories:YES attributes:nil error:&err]);

    // Without intermediates, existing dir fails with NSFileWriteFileExistsError.
    err = nil;
    CHECK(![fm createDirectoryAtPath:nested withIntermediateDirectories:NO attributes:nil error:&err]);
    CHECK(err.code == NSFileWriteFileExistsError);

    // URL variant.
    NSURL *urlDir = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"url/dir"]];
    CHECK([fm createDirectoryAtURL:urlDir withIntermediateDirectories:YES attributes:nil error:&err]);

    BOOL isDir = NO;
    CHECK([fm fileExistsAtPath:nested]);
    CHECK([fm fileExistsAtPath:nested isDirectory:&isDir] && isDir);

    // Create file with explicit permissions and check attributes.
    NSString *filePath = [nested stringByAppendingPathComponent:@"hello.txt"];
    NSData *payload = [@"foundation-vfs-payload" dataUsingEncoding:NSUTF8StringEncoding];
    NSDictionary *createAttrs = @{NSFilePosixPermissions : @(0640)};
    CHECK([fm createFileAtPath:filePath contents:payload attributes:createAttrs]);

    // Creating a directory where a file already exists must fail.
    err = nil;
    CHECK(![fm createDirectoryAtPath:filePath withIntermediateDirectories:YES attributes:nil error:&err]);
    CHECK(err.code == NSFileWriteFileExistsError);

    isDir = YES;
    CHECK([fm fileExistsAtPath:filePath isDirectory:&isDir] && !isDir);
    CHECK([fm isReadableFileAtPath:filePath]);
    CHECK([fm isWritableFileAtPath:filePath]);
    CHECK(![fm isExecutableFileAtPath:filePath]);
    CHECK([fm isDeletableFileAtPath:filePath]);
    CHECK([[fm contentsAtPath:filePath] isEqualToData:payload]);

    NSDictionary *attrs = [fm attributesOfItemAtPath:filePath error:&err];
    CHECK(attrs != nil);
    CHECK([attrs[NSFileType] isEqualToString:NSFileTypeRegular]);
    CHECK([attrs[NSFileSize] unsignedLongLongValue] == payload.length);
    CHECK(([attrs[NSFilePosixPermissions] unsignedLongValue] & 0777) == 0640);
    CHECK([attrs[NSFileReferenceCount] unsignedLongValue] == 1);
    CHECK([attrs[NSFileSystemFileNumber] unsignedLongLongValue] != 0);
    CHECK(attrs[NSFileModificationDate] != nil);
    CHECK(attrs[NSFileCreationDate] != nil);

    // setAttributes: permissions, dates, immutable flag.
    NSDate *targetDate = [NSDate dateWithTimeIntervalSince1970:1700000000];
    CHECK([fm setAttributes:@{
        NSFilePosixPermissions : @(0755),
        NSFileModificationDate : targetDate,
        NSFileImmutable : @YES,
    }
               ofItemAtPath:filePath
                      error:&err]);
    attrs = [fm attributesOfItemAtPath:filePath error:&err];
    CHECK(([attrs[NSFilePosixPermissions] unsignedLongValue] & 0777) == 0755);
    CHECK([fm isExecutableFileAtPath:filePath]);
    CHECK([attrs[NSFileImmutable] boolValue]);
    CHECK(fabs([attrs[NSFileModificationDate] timeIntervalSince1970] - 1700000000) < 1.0);
    CHECK([fm setAttributes:@{NSFileImmutable : @NO} ofItemAtPath:filePath error:&err]);

    // File system attributes.
    NSDictionary *fsAttrs = [fm attributesOfFileSystemForPath:root error:&err];
    CHECK(fsAttrs != nil);
    CHECK([fsAttrs[NSFileSystemSize] unsignedLongLongValue] > 0);
    CHECK([fsAttrs[NSFileSystemFreeSize] unsignedLongLongValue] > 0);
}

static void test_links_and_symlinks(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    NSString *target = [root stringByAppendingPathComponent:@"target.txt"];
    CHECK([fm createFileAtPath:target contents:[@"link-body" dataUsingEncoding:NSUTF8StringEncoding] attributes:nil]);

    // Symlink via path (relative target) and URL (absolute target).
    NSString *relLink = [root stringByAppendingPathComponent:@"rel.lnk"];
    CHECK([fm createSymbolicLinkAtPath:relLink withDestinationPath:@"target.txt" error:&err]);
    NSString *dest = [fm destinationOfSymbolicLinkAtPath:relLink error:&err];
    CHECK([dest isEqualToString:@"target.txt"]);

    NSDictionary *linkAttrs = [fm attributesOfItemAtPath:relLink error:&err];
    CHECK([linkAttrs[NSFileType] isEqualToString:NSFileTypeSymbolicLink]);
    BOOL isDir = YES;
    CHECK([fm fileExistsAtPath:relLink isDirectory:&isDir] && !isDir);
    CHECK([[fm contentsAtPath:relLink] isEqualToData:[@"link-body" dataUsingEncoding:NSUTF8StringEncoding]]);

    NSURL *absLinkURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"abs.lnk"]];
    CHECK([fm createSymbolicLinkAtURL:absLinkURL withDestinationURL:[NSURL fileURLWithPath:target] error:&err]);
    NSString *absDest = [fm destinationOfSymbolicLinkAtPath:absLinkURL.path error:&err];
    CHECK([absDest isEqualToString:target] || [absDest isEqualToString:[@"/private" stringByAppendingString:target]]);
    CHECK([[fm contentsAtPath:absLinkURL.path] isEqualToData:[@"link-body" dataUsingEncoding:NSUTF8StringEncoding]]);

    // Broken symlink: fileExistsAtPath is NO, attributesOfItemAtPath succeeds, URL reachable is YES.
    NSString *broken = [root stringByAppendingPathComponent:@"broken.lnk"];
    CHECK([fm createSymbolicLinkAtPath:broken withDestinationPath:@"does-not-exist" error:&err]);
    CHECK(![fm fileExistsAtPath:broken]);
    CHECK([[fm attributesOfItemAtPath:broken error:&err][NSFileType] isEqualToString:NSFileTypeSymbolicLink]);
    CHECK([[NSURL fileURLWithPath:broken] checkResourceIsReachableAndReturnError:&err]);

    // Hard link via path and URL.
    NSString *hardPath = [root stringByAppendingPathComponent:@"hard1.txt"];
    NSURL *hardURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"hard2.txt"]];
    CHECK([fm linkItemAtPath:target toPath:hardPath error:&err]);
    CHECK([fm linkItemAtURL:[NSURL fileURLWithPath:target] toURL:hardURL error:&err]);
    NSDictionary *tAttrs = [fm attributesOfItemAtPath:target error:&err];
    NSDictionary *hAttrs = [fm attributesOfItemAtPath:hardPath error:&err];
    CHECK([tAttrs[NSFileSystemFileNumber] isEqual:hAttrs[NSFileSystemFileNumber]]);
    CHECK([tAttrs[NSFileReferenceCount] unsignedLongValue] == 3);
    CHECK([fm contentsEqualAtPath:target andPath:hardPath]);
}

static void test_listing_and_enumeration(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    NSString *tree = [root stringByAppendingPathComponent:@"tree"];
    CHECK([fm createDirectoryAtPath:[tree stringByAppendingPathComponent:@"sub/deep"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:&err]);
    CHECK([fm createDirectoryAtPath:[tree stringByAppendingPathComponent:@"skipme/inner"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:&err]);
    CHECK([fm createFileAtPath:[tree stringByAppendingPathComponent:@"visible.txt"]
                      contents:[@"v" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:nil]);
    CHECK([fm createFileAtPath:[tree stringByAppendingPathComponent:@".dotfile"]
                      contents:[@"d" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:nil]);
    NSString *flagged = [tree stringByAppendingPathComponent:@"flagged.txt"];
    CHECK([fm createFileAtPath:flagged contents:[@"h" dataUsingEncoding:NSUTF8StringEncoding] attributes:nil]);
    CHECK([[NSURL fileURLWithPath:flagged] setResourceValue:@YES forKey:NSURLIsHiddenKey error:&err]);
    CHECK([fm createFileAtPath:[tree stringByAppendingPathComponent:@"sub/deep/leaf.txt"]
                      contents:[@"l" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:nil]);
    CHECK([fm createFileAtPath:[tree stringByAppendingPathComponent:@"skipme/inner/ignored.txt"]
                      contents:[@"x" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:nil]);

    // contentsOfDirectoryAtPath:
    NSArray<NSString *> *names = [fm contentsOfDirectoryAtPath:tree error:&err];
    CHECK(names != nil);
    CHECK([names containsObject:@"visible.txt"]);
    CHECK([names containsObject:@".dotfile"]);
    CHECK([names containsObject:@"flagged.txt"]);
    CHECK([names containsObject:@"sub"]);
    CHECK(![names containsObject:@"."] && ![names containsObject:@".."]);

    // contentsOfDirectoryAtURL: skipping hidden files (dotfile AND UF_HIDDEN).
    NSArray<NSURL *> *visibleURLs = [fm contentsOfDirectoryAtURL:[NSURL fileURLWithPath:tree]
                                      includingPropertiesForKeys:@[ NSURLIsDirectoryKey ]
                                                         options:NSDirectoryEnumerationSkipsHiddenFiles
                                                           error:&err];
    CHECK(visibleURLs != nil);
    NSMutableSet<NSString *> *visibleNames = [NSMutableSet set];
    for (NSURL *u in visibleURLs) {
        [visibleNames addObject:u.lastPathComponent];
    }
    CHECK([visibleNames containsObject:@"visible.txt"]);
    CHECK([visibleNames containsObject:@"sub"]);
    CHECK(![visibleNames containsObject:@".dotfile"]);
    CHECK(![visibleNames containsObject:@"flagged.txt"]);

    // enumeratorAtPath: with skipDescendants, level, fileAttributes, directoryAttributes.
    NSDirectoryEnumerator *pe = [fm enumeratorAtPath:tree];
    CHECK(pe != nil);
    CHECK(pe.directoryAttributes != nil);
    NSMutableSet<NSString *> *seenPaths = [NSMutableSet set];
    NSString *rel;
    while ((rel = [pe nextObject]) != nil) {
        [seenPaths addObject:rel];
        CHECK(pe.fileAttributes != nil);
        if ([rel isEqualToString:@"skipme"]) {
            CHECK(pe.level == 1);
            [pe skipDescendants];
        } else if ([rel isEqualToString:@"sub/deep/leaf.txt"]) {
            CHECK(pe.level == 3);
        }
    }
    CHECK([seenPaths containsObject:@"sub/deep/leaf.txt"]);
    CHECK([seenPaths containsObject:@"skipme"]);
    CHECK(![seenPaths containsObject:@"skipme/inner/ignored.txt"]);

    // enumeratorAtURL: shallow + skip hidden.
    NSDirectoryEnumerator *ue = [fm enumeratorAtURL:[NSURL fileURLWithPath:tree]
                         includingPropertiesForKeys:nil
                                            options:NSDirectoryEnumerationSkipsSubdirectoryDescendants |
                                                    NSDirectoryEnumerationSkipsHiddenFiles
                                       errorHandler:nil];
    NSMutableSet<NSString *> *shallowNames = [NSMutableSet set];
    for (NSURL *u in ue) {
        [shallowNames addObject:u.lastPathComponent];
    }
    CHECK([shallowNames containsObject:@"visible.txt"]);
    CHECK([shallowNames containsObject:@"sub"]);
    CHECK(![shallowNames containsObject:@"leaf.txt"]);
    CHECK(![shallowNames containsObject:@".dotfile"]);
    CHECK(![shallowNames containsObject:@"flagged.txt"]);

    // enumeratorAtURL: post-order directory visitation.
    NSDirectoryEnumerator *post = [fm enumeratorAtURL:[NSURL fileURLWithPath:tree]
                           includingPropertiesForKeys:nil
                                              options:NSDirectoryEnumerationIncludesDirectoriesPostOrder |
                                                      NSDirectoryEnumerationSkipsHiddenFiles
                                         errorHandler:nil];
    NSUInteger subPre = 0, subPost = 0;
    for (NSURL *u in post) {
        if ([u.lastPathComponent isEqualToString:@"sub"]) {
            if (post.isEnumeratingDirectoryPostOrder) {
                ++subPost;
            } else {
                ++subPre;
            }
        }
    }
    CHECK(subPre == 1 && subPost == 1);

    // subpathsOfDirectoryAtPath:
    NSArray<NSString *> *subpaths = [fm subpathsOfDirectoryAtPath:tree error:&err];
    CHECK([subpaths containsObject:@"sub/deep/leaf.txt"]);
    CHECK([subpaths containsObject:@"skipme/inner/ignored.txt"]);
}

static void test_copy_move_replace_remove(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    NSString *srcDir = [root stringByAppendingPathComponent:@"src"];
    CHECK([fm createDirectoryAtPath:[srcDir stringByAppendingPathComponent:@"inner"]
        withIntermediateDirectories:YES
                         attributes:nil
                              error:&err]);
    CHECK([fm createFileAtPath:[srcDir stringByAppendingPathComponent:@"inner/data.bin"]
                      contents:[@"copy-content" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:nil]);
    CHECK([fm createSymbolicLinkAtPath:[srcDir stringByAppendingPathComponent:@"sym"]
                   withDestinationPath:@"inner/data.bin"
                                 error:&err]);

    // Recursive copy (preserving symlink) + contentsEqualAtPath:andPath:.
    NSString *dstDir = [root stringByAppendingPathComponent:@"dst"];
    CHECK([fm copyItemAtPath:srcDir toPath:dstDir error:&err]);
    CHECK([fm contentsEqualAtPath:srcDir andPath:dstDir]);
    CHECK([[fm destinationOfSymbolicLinkAtPath:[dstDir stringByAppendingPathComponent:@"sym"]
                                         error:&err] isEqualToString:@"inner/data.bin"]);

    // Copy to existing destination must fail with EEXIST.
    err = nil;
    CHECK(![fm copyItemAtPath:srcDir toPath:dstDir error:&err]);
    CHECK(err.code == NSFileWriteFileExistsError);

    // Move directory via URL.
    NSURL *movedURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"moved"]];
    CHECK([fm moveItemAtURL:[NSURL fileURLWithPath:dstDir] toURL:movedURL error:&err]);
    CHECK(![fm fileExistsAtPath:dstDir]);
    CHECK([fm fileExistsAtPath:[movedURL.path stringByAppendingPathComponent:@"inner/data.bin"]]);

    // replaceItemAtURL: with backup deletion and backup retention.
    NSURL *origURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"orig.txt"]];
    NSURL *rep1URL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"rep1.txt"]];
    NSURL *rep2URL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"rep2.txt"]];
    CHECK([@"v1" writeToURL:origURL atomically:YES encoding:NSUTF8StringEncoding error:&err]);
    CHECK([@"v2" writeToURL:rep1URL atomically:YES encoding:NSUTF8StringEncoding error:&err]);
    CHECK([@"v3" writeToURL:rep2URL atomically:YES encoding:NSUTF8StringEncoding error:&err]);

    NSURL *resulting = nil;
    CHECK([fm replaceItemAtURL:origURL
                 withItemAtURL:rep1URL
                backupItemName:@"orig.bak"
                       options:0
              resultingItemURL:&resulting
                         error:&err]);
    CHECK(resulting != nil);
    CHECK(![fm fileExistsAtPath:rep1URL.path]);
    CHECK(![fm fileExistsAtPath:[root stringByAppendingPathComponent:@"orig.bak"]]);
    CHECK([[NSString stringWithContentsOfURL:origURL encoding:NSUTF8StringEncoding error:&err] isEqualToString:@"v2"]);

    CHECK([fm replaceItemAtURL:origURL
                 withItemAtURL:rep2URL
                backupItemName:@"orig.keep.bak"
                       options:NSFileManagerItemReplacementWithoutDeletingBackupItem
              resultingItemURL:&resulting
                         error:&err]);
    CHECK([[NSString stringWithContentsOfURL:origURL encoding:NSUTF8StringEncoding error:&err] isEqualToString:@"v3"]);
    CHECK([[NSString stringWithContentsOfFile:[root stringByAppendingPathComponent:@"orig.keep.bak"]
                                     encoding:NSUTF8StringEncoding
                                        error:&err] isEqualToString:@"v2"]);

    // Recursive remove.
    CHECK([fm removeItemAtPath:movedURL.path error:&err]);
    CHECK(![fm fileExistsAtPath:movedURL.path]);
    CHECK([fm removeItemAtURL:[NSURL fileURLWithPath:srcDir] error:&err]);
    CHECK(![fm fileExistsAtPath:srcDir]);

    // Directory change & cwd.
    NSString *savedCwd = [fm currentDirectoryPath];
    CHECK([fm changeCurrentDirectoryPath:root]);
    CHECK([[fm currentDirectoryPath] isEqualToString:root] ||
          [[fm currentDirectoryPath] isEqualToString:[@"/private" stringByAppendingString:root]]);
    CHECK([fm changeCurrentDirectoryPath:savedCwd]);
}

static void test_data_string_plist_handle(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    // Large (256 KB) atomic write + NSDataReadingMappedIfSafe read (must never fail with ENODEV).
    NSMutableData *large = [NSMutableData dataWithLength:256 * 1024];
    uint8_t *bytes = large.mutableBytes;
    for (size_t i = 0; i < large.length; ++i) {
        bytes[i] = (uint8_t)((i * 31 + 7) & 0xFF);
    }
    NSString *binPath = [root stringByAppendingPathComponent:@"mapped.bin"];
    NSURL *binURL = [NSURL fileURLWithPath:binPath];
    CHECK([large writeToFile:binPath options:NSDataWritingAtomic | NSDataWritingWithoutOverwriting error:&err]);

    // Second write with WithoutOverwriting must fail.
    err = nil;
    CHECK(![large writeToFile:binPath options:NSDataWritingAtomic | NSDataWritingWithoutOverwriting error:&err]);
    CHECK(err.code == NSFileWriteFileExistsError);

    NSData *mappedPath = [NSData dataWithContentsOfFile:binPath options:NSDataReadingMappedIfSafe error:&err];
    CHECK([mappedPath isEqualToData:large]);
    NSData *mappedURL = [NSData dataWithContentsOfURL:binURL options:NSDataReadingMappedIfSafe error:&err];
    CHECK([mappedURL isEqualToData:large]);
    NSData *plainPath = [NSData dataWithContentsOfFile:binPath];
    CHECK([plainPath isEqualToData:large]);
    NSMutableData *mutRead = [NSMutableData dataWithContentsOfFile:binPath];
    CHECK([mutRead isEqualToData:large]);
    [mutRead appendBytes:"!" length:1];
    CHECK(mutRead.length == large.length + 1);

    // Atomic overwrite preserves existing regular file permissions.
    NSString *secretPath = [root stringByAppendingPathComponent:@"secret.dat"];
    CHECK([fm createFileAtPath:secretPath
                      contents:[@"old" dataUsingEncoding:NSUTF8StringEncoding]
                    attributes:@{
                        NSFilePosixPermissions : @(0600)
                    }]);
    CHECK([[@"new-secret" dataUsingEncoding:NSUTF8StringEncoding] writeToFile:secretPath
                                                                      options:NSDataWritingAtomic
                                                                        error:&err]);
    NSDictionary *secretAttrs = [fm attributesOfItemAtPath:secretPath error:&err];
    CHECK(([secretAttrs[NSFilePosixPermissions] unsignedLongValue] & 0777) == 0600);
    CHECK([[NSString stringWithContentsOfFile:secretPath encoding:NSUTF8StringEncoding
                                        error:&err] isEqualToString:@"new-secret"]);

    // Empty 0-byte data round-trip.
    NSURL *emptyURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"empty.bin"]];
    CHECK([[NSData data] writeToURL:emptyURL atomically:YES]);
    NSData *emptyRead = [NSData dataWithContentsOfURL:emptyURL options:NSDataReadingMappedIfSafe error:&err];
    CHECK(emptyRead != nil && emptyRead.length == 0);

    // NSString round-trip (encoding & usedEncoding) + symlink resolution.
    NSString *strPath = [root stringByAppendingPathComponent:@"text.utf8"];
    NSString *sample = @"Hello Swipterm APFS \u2713";
    CHECK([sample writeToFile:strPath atomically:YES encoding:NSUTF8StringEncoding error:&err]);
    NSString *readBack = [NSString stringWithContentsOfFile:strPath encoding:NSUTF8StringEncoding error:&err];
    CHECK([readBack isEqualToString:sample]);
    NSStringEncoding used = 0;
    NSString *autoRead = [NSString stringWithContentsOfURL:[NSURL fileURLWithPath:strPath]
                                              usedEncoding:&used
                                                     error:&err];
    CHECK([autoRead isEqualToString:sample] && used == NSUTF8StringEncoding);

    // NSDictionary plist atomic write + read.
    NSURL *plistURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"prefs.plist"]];
    NSDictionary *dict = @{@"name" : @"swipterm", @"count" : @42, @"items" : @[ @"a", @"b" ]};
    CHECK([dict writeToURL:plistURL error:&err]);
    NSDictionary *loaded = [NSDictionary dictionaryWithContentsOfURL:plistURL error:&err];
    CHECK([loaded isEqualToDictionary:dict]);

    // NSFileHandle read / write / update.
    NSString *fhPath = [root stringByAppendingPathComponent:@"handle.dat"];
    CHECK([@"abcdef" writeToFile:fhPath atomically:NO encoding:NSUTF8StringEncoding error:&err]);
    NSFileHandle *updater = [NSFileHandle fileHandleForUpdatingAtPath:fhPath];
    CHECK(updater != nil);
    [updater seekToFileOffset:2];
    [updater writeData:[@"XY" dataUsingEncoding:NSUTF8StringEncoding]];
    [updater closeFile];
    NSFileHandle *reader = [NSFileHandle fileHandleForReadingFromURL:[NSURL fileURLWithPath:fhPath] error:&err];
    CHECK(reader != nil);
    NSData *fhData = [reader readDataToEndOfFile];
    [reader closeFile];
    CHECK([fhData isEqualToData:[@"abXYef" dataUsingEncoding:NSUTF8StringEncoding]]);
}

static void test_url_resources_and_bundle(NSString *root) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;

    NSString *resPath = [root stringByAppendingPathComponent:@"resource.txt"];
    CHECK([@"1234567890" writeToFile:resPath atomically:YES encoding:NSUTF8StringEncoding error:&err]);
    NSURL *url = [NSURL fileURLWithPath:resPath];

    CHECK([url checkResourceIsReachableAndReturnError:&err]);
    CHECK(![[NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"nope"]]
        checkResourceIsReachableAndReturnError:&err]);

    id val = nil;
    CHECK([url getResourceValue:&val forKey:NSURLFileSizeKey error:&err]);
    CHECK([val unsignedLongLongValue] == 10);

    NSDictionary *vals = [url resourceValuesForKeys:@[
        NSURLNameKey,
        NSURLIsRegularFileKey,
        NSURLIsDirectoryKey,
        NSURLIsSymbolicLinkKey,
        NSURLIsReadableKey,
        NSURLIsWritableKey,
        NSURLFileSizeKey,
        NSURLFileResourceTypeKey,
        NSURLFileResourceIdentifierKey,
        NSURLParentDirectoryURLKey,
        NSURLVolumeIsReadOnlyKey,
        NSURLVolumeTotalCapacityKey,
        NSURLVolumeSupportsExtendedSecurityKey,
        NSURLVolumeSupportsAccessPermissionsKey,
    ]
                                              error:&err];
    CHECK(vals != nil);
    CHECK([vals[NSURLNameKey] isEqualToString:@"resource.txt"]);
    CHECK([vals[NSURLIsRegularFileKey] boolValue]);
    CHECK(![vals[NSURLIsDirectoryKey] boolValue]);
    CHECK(![vals[NSURLIsSymbolicLinkKey] boolValue]);
    CHECK([vals[NSURLIsReadableKey] boolValue]);
    CHECK([vals[NSURLIsWritableKey] boolValue]);
    CHECK([vals[NSURLFileSizeKey] unsignedLongLongValue] == 10);
    CHECK([vals[NSURLFileResourceTypeKey] isEqualToString:NSURLFileResourceTypeRegular]);
    CHECK(vals[NSURLFileResourceIdentifierKey] != nil);
    CHECK(vals[NSURLParentDirectoryURLKey] != nil);
    CHECK(![vals[NSURLVolumeIsReadOnlyKey] boolValue]);
    CHECK([vals[NSURLVolumeTotalCapacityKey] unsignedLongLongValue] > 0);
    CHECK([vals[NSURLVolumeSupportsExtendedSecurityKey] boolValue]);
    CHECK([vals[NSURLVolumeSupportsAccessPermissionsKey] boolValue]);

    // setResourceValues: hidden, excluded-from-backup, modification date, rename.
    NSDate *newMod = [NSDate dateWithTimeIntervalSince1970:1710000000];
    CHECK([url setResourceValues:@{
        NSURLIsHiddenKey : @YES,
        NSURLIsExcludedFromBackupKey : @YES,
        NSURLContentModificationDateKey : newMod,
    }
                           error:&err]);
    id hidden = nil, excluded = nil, modDate = nil;
    CHECK([url getResourceValue:&hidden forKey:NSURLIsHiddenKey error:&err] && [hidden boolValue]);
    CHECK([url getResourceValue:&excluded forKey:NSURLIsExcludedFromBackupKey error:&err] && [excluded boolValue]);
    CHECK([url getResourceValue:&modDate forKey:NSURLContentModificationDateKey error:&err] &&
          fabs([modDate timeIntervalSince1970] - 1710000000) < 1.0);
    CHECK([url setResourceValue:@"renamed.txt" forKey:NSURLNameKey error:&err]);
    CHECK(![fm fileExistsAtPath:resPath]);
    CHECK([fm fileExistsAtPath:[root stringByAppendingPathComponent:@"renamed.txt"]]);

    // Symlink resolution via NSURL and NSString.
    NSString *symPath = [root stringByAppendingPathComponent:@"to-renamed.lnk"];
    CHECK([fm createSymbolicLinkAtPath:symPath withDestinationPath:@"renamed.txt" error:&err]);
    NSString *resolvedStr = [symPath stringByResolvingSymlinksInPath];
    NSURL *resolvedURL = [[NSURL fileURLWithPath:symPath] URLByResolvingSymlinksInPath];
    CHECK([resolvedStr.lastPathComponent isEqualToString:@"renamed.txt"]);
    CHECK([resolvedURL.lastPathComponent isEqualToString:@"renamed.txt"]);

    // NSBundle loading from APFS container.
    NSString *bundlePath = [root stringByAppendingPathComponent:@"Sample.bundle"];
    NSString *resourcesDir = [bundlePath stringByAppendingPathComponent:@"Contents/Resources"];
    CHECK([fm createDirectoryAtPath:resourcesDir withIntermediateDirectories:YES attributes:nil error:&err]);
    NSDictionary *infoPlist = @{
        @"CFBundleIdentifier" : @"io.swipterm.test.sample",
        @"CFBundleName" : @"Sample",
        @"CFBundleVersion" : @"1.0",
        @"CFBundlePackageType" : @"BNDL",
    };
    CHECK([infoPlist writeToFile:[bundlePath stringByAppendingPathComponent:@"Contents/Info.plist"] atomically:YES]);
    CHECK([@"bundle-greeting" writeToFile:[resourcesDir stringByAppendingPathComponent:@"greet.txt"]
                               atomically:YES
                                 encoding:NSUTF8StringEncoding
                                    error:&err]);
    NSBundle *bundle = [NSBundle bundleWithPath:bundlePath];
    CHECK(bundle != nil);
    CHECK([bundle.bundleIdentifier isEqualToString:@"io.swipterm.test.sample"]);
    NSString *greetPath = [bundle pathForResource:@"greet" ofType:@"txt"];
    CHECK(greetPath != nil);
    CHECK([[NSString stringWithContentsOfFile:greetPath encoding:NSUTF8StringEncoding
                                        error:&err] isEqualToString:@"bundle-greeting"]);

    // Type identifiers and bookmarks for packages, files, and directories.
    NSString *appPath = [root stringByAppendingPathComponent:@"Demo.app"];
    CHECK([fm createDirectoryAtPath:appPath withIntermediateDirectories:YES attributes:nil error:&err]);
    NSURL *appURL = [NSURL fileURLWithPath:appPath isDirectory:YES];
    NSDictionary *appVals = [appURL resourceValuesForKeys:@[ NSURLTypeIdentifierKey, NSURLContentTypeKey, NSURLIsPackageKey ]
                                                    error:&err];
    CHECK(appVals != nil);
    CHECK([appVals[NSURLTypeIdentifierKey] isEqualToString:@"com.apple.application-bundle"]);
    CHECK([[appVals[NSURLContentTypeKey] valueForKey:@"identifier"] isEqualToString:@"com.apple.application-bundle"]);
    CHECK([appVals[NSURLIsPackageKey] boolValue]);

    NSString *ipaPath = [root stringByAppendingPathComponent:@"Demo.ipa"];
    CHECK([@"ipa-bytes" writeToFile:ipaPath atomically:YES encoding:NSUTF8StringEncoding error:&err]);
    NSDictionary *ipaVals = [[NSURL fileURLWithPath:ipaPath] resourceValuesForKeys:@[ NSURLTypeIdentifierKey, NSURLContentTypeKey ]
                                                                             error:&err];
    CHECK([ipaVals[NSURLTypeIdentifierKey] isEqualToString:@"com.apple.itunes.ipa"]);
    CHECK([[ipaVals[NSURLContentTypeKey] valueForKey:@"identifier"] isEqualToString:@"com.apple.itunes.ipa"]);

    NSData *bookmark = [appURL bookmarkDataWithOptions:0
                        includingResourceValuesForKeys:@[ NSURLNameKey, NSURLIsDirectoryKey ]
                                         relativeToURL:nil
                                                 error:&err];
    CHECK(bookmark != nil && bookmark.length > 0);
    NSDictionary *bmVals = [NSURL resourceValuesForKeys:@[ NSURLNameKey, NSURLIsDirectoryKey ] fromBookmarkData:bookmark];
    CHECK([bmVals[NSURLNameKey] isEqualToString:@"Demo.app"]);
    CHECK([bmVals[NSURLIsDirectoryKey] boolValue]);

    BOOL stale = YES;
    NSURL *resolvedApp = [NSURL URLByResolvingBookmarkData:bookmark
                                                   options:NSURLBookmarkResolutionWithoutUI |
                                                           NSURLBookmarkResolutionWithoutMounting |
                                                           NSURLBookmarkResolutionWithoutImplicitStartAccessing
                                             relativeToURL:nil
                                       bookmarkDataIsStale:&stale
                                                     error:&err];
    CHECK(resolvedApp != nil && !stale);
    CHECK([resolvedApp isEqual:appURL]);
    CHECK([resolvedApp startAccessingSecurityScopedResource]);
    [resolvedApp stopAccessingSecurityScopedResource];

    NSURL *bmFileURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"demo.bookmark"]];
    CHECK([NSURL writeBookmarkData:bookmark toURL:bmFileURL options:0 error:&err]);
    NSData *loadedBm = [NSURL bookmarkDataWithContentsOfURL:bmFileURL error:&err];
    CHECK([loadedBm isEqualToData:bookmark]);

    // Missing URL bookmark creation fails with Cocoa 260.
    err = nil;
    NSURL *missingURL = [NSURL fileURLWithPath:[root stringByAppendingPathComponent:@"does-not-exist.app"]];
    CHECK([missingURL bookmarkDataWithOptions:0 includingResourceValuesForKeys:nil relativeToURL:nil error:&err] == nil);
    CHECK(err != nil && [err.domain isEqualToString:NSCocoaErrorDomain] && err.code == NSFileReadNoSuchFileError);
}

static void run_persist(NSString *dir) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;
    [fm removeItemAtPath:dir error:nil];
    NSString *nested = [dir stringByAppendingPathComponent:@"Library/Accounts"];
    CHECK([fm createDirectoryAtPath:nested withIntermediateDirectories:YES attributes:nil error:&err]);
    CHECK(
        [@{@"account" : @"persisted",
           @"rev" : @7} writeToURL:[NSURL fileURLWithPath:[nested stringByAppendingPathComponent:@"state.plist"]]
                             error:&err]);
    NSData *blob = [@"atomic-persisted-blob" dataUsingEncoding:NSUTF8StringEncoding];
    CHECK([blob writeToFile:[nested stringByAppendingPathComponent:@"blob.dat"]
                    options:NSDataWritingAtomic
                      error:&err]);
    CHECK([fm createSymbolicLinkAtPath:[dir stringByAppendingPathComponent:@"current"]
                   withDestinationPath:@"Library/Accounts/blob.dat"
                                 error:&err]);
}

static void run_verify(NSString *dir) {
    NSFileManager *fm = [NSFileManager defaultManager];
    NSError *err = nil;
    NSString *nested = [dir stringByAppendingPathComponent:@"Library/Accounts"];
    BOOL isDir = NO;
    CHECK([fm fileExistsAtPath:nested isDirectory:&isDir] && isDir);
    NSDictionary *state = [NSDictionary
        dictionaryWithContentsOfURL:[NSURL fileURLWithPath:[nested stringByAppendingPathComponent:@"state.plist"]]
                              error:&err];
    CHECK([state[@"account"] isEqualToString:@"persisted"] && [state[@"rev"] integerValue] == 7);
    NSData *blob = [NSData dataWithContentsOfFile:[nested stringByAppendingPathComponent:@"blob.dat"]
                                          options:NSDataReadingMappedIfSafe
                                            error:&err];
    CHECK([blob isEqualToData:[@"atomic-persisted-blob" dataUsingEncoding:NSUTF8StringEncoding]]);
    NSString *link = [dir stringByAppendingPathComponent:@"current"];
    CHECK([[fm destinationOfSymbolicLinkAtPath:link error:&err] isEqualToString:@"Library/Accounts/blob.dat"]);
    CHECK([[fm contentsAtPath:link] isEqualToData:blob]);
    CHECK([fm removeItemAtPath:dir error:&err]);
}

int main(int argc, char **argv) {
    @autoreleasepool {
        if (argc == 3 && strcmp(argv[1], "persist") == 0) {
            run_persist([NSString stringWithUTF8String:argv[2]]);
            return 0;
        }
        if (argc == 3 && strcmp(argv[1], "verify") == 0) {
            run_verify([NSString stringWithUTF8String:argv[2]]);
            return 0;
        }
        NSFileManager *fm = [NSFileManager defaultManager];
        NSString *root = [NSString stringWithFormat:@"/tmp/foundation-test-%d", getpid()];
        NSError *err = nil;
        [fm removeItemAtPath:root error:nil];
        CHECK([fm createDirectoryAtPath:root withIntermediateDirectories:YES attributes:nil error:&err]);

        test_directories_and_attributes(root);
        test_links_and_symlinks(root);
        test_listing_and_enumeration(root);
        test_copy_move_replace_remove(root);
        test_data_string_plist_handle(root);
        test_url_resources_and_bundle(root);

        CHECK([fm removeItemAtPath:root error:&err]);
    }
    return 0;
}
