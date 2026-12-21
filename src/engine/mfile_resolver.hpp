// src/engine/mfile_resolver.hpp
//
// M-file search path, VFS stat/mtime cache, lazy .m loader, and symbol resolution
// across namespaces, imports, private/ and @class folders.
#pragma once

#include <keel/array.h>
#include <keel/core.h>
#include <keel/hash_map.h>
#include <keel/hash_set.h>
#include <keel/ref.h>
#include <keel/smart_ptr.h>
#include <keel/string.h>
#include <numkit/sys/plugin.hpp>

namespace numkit {

class Environment;
struct EngineImpl;
struct Import;
struct UserFunction;

struct MFileCacheEntry
{
    keel::String fullPath;
    keel::i64 mtime = 0;
    keel::i64 mtimeNs = 0;
    keel::i64 fileSize = -1;
    keel::String contentHash;
    keel::Arc<const keel::String> sourceCode;
    bool hasExternal = false;
    bool isScript = false;
    keel::String scriptLeafName;
    keel::String originFs;
    keel::String originDir;
    keel::String originFile;
};

struct MFileResolverState
{
    keel::Array<keel::String> mPath;
    keel::HashMap<keel::String, MFileCacheEntry> mFileCache;
    keel::HashSet<keel::String> mFileMissCache;
};

enum class SearchPathPos : keel::u8 { Begin, End };

class MFileResolver
{
public:
    explicit MFileResolver(EngineImpl &eng) noexcept : eng_(eng) {}

    MFileResolverState &state() noexcept { return state_; }
    const MFileResolverState &state() const noexcept { return state_; }

    void addPath(keel::StringRef dir);
    void rmPath(keel::StringRef dir);
    bool addValidatedDirectory(keel::StringRef dir, SearchPathPos pos, keel::usize *ioFrontIdx = nullptr);
    bool rmValidatedDirectory(keel::StringRef dir);
    const keel::Array<keel::String> &path() const noexcept { return state_.mPath; }
    void rehashMFiles();
    void refreshStaleMFiles();
    void reloadEvictedClassBases(keel::ArrayRef<keel::String> bases);

    const ExternalFunc *findExternal(keel::StringRef name, const Environment *env = nullptr) const;
    keel::String bareNameSource(keel::StringRef name) const;
    bool isKnownLeafName(keel::StringRef name) const;
    bool importTargetExists(const Import &imp) const;

    const UserFunction *lookupUserFunction(keel::StringRef name, const Environment *env);
    keel::Arc<UserFunction> lookupUserFunctionArc(keel::StringRef name, const Environment *env);

    const UserFunction *resolveMFile(keel::StringRef name);
    const UserFunction *resolvePrivateMFile(keel::StringRef name);
    const UserFunction *resolveAtFolderClass(keel::StringRef name);
    void dropFileClassCtorExternal(keel::StringRef name);

private:
    EngineImpl &eng_;
    MFileResolverState state_;
};

} // namespace numkit
