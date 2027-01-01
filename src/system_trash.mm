// Use the system's recoverable operation, including its actual destination
// when another item in Trash has the same name. There is no unlink fallback.
#import <Foundation/Foundation.h>
#include <string>

namespace spklib {
bool trash_file(const std::string& path, std::string& destination) {
    @autoreleasepool {
        NSURL* source = [NSURL fileURLWithFileSystemRepresentation:path.c_str() isDirectory:NO relativeToURL:nil];
        NSURL* result = nil;
        if (!source || ![NSFileManager.defaultManager trashItemAtURL:source resultingItemURL:&result error:nullptr])
            return false;
        if (const char* moved = result.fileSystemRepresentation) destination = moved;
        return true;
    }
}
}  // namespace spklib
