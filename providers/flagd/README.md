# flagd Provider for OpenFeature

A C++ implementation of the OpenFeature provider for [flagd](https://flagd.dev/), enabling dynamic
feature flag evaluation in your applications.

## Offline mode (File resolver)

The provider can evaluate flags from a local flag definition file instead of connecting to a flagd
instance. Evaluation is performed in-process, using the same JsonLogic evaluator as the in-process
resolver.

Offline mode is enabled by setting an offline flag source path, either in code or with the
`FLAGD_OFFLINE_FLAG_SOURCE_PATH` environment variable. A non-empty path takes precedence over the
host, port, target URI and socket path settings.

```cpp
#include "flagd/configuration.h"
#include "flagd/provider.h"

flagd::FlagdProviderConfig config;
config.SetOfflineFlagSourcePath("/path/to/flags.json");

auto provider = std::make_shared<flagd::FlagdProvider>(config);
openfeature::OpenFeatureAPI::GetInstance().SetProviderAndWait(provider);
```

| Option                     | Environment variable             | Default | Description                                     |
| -------------------------- | -------------------------------- | ------- | ----------------------------------------------- |
| `SetOfflineFlagSourcePath` | `FLAGD_OFFLINE_FLAG_SOURCE_PATH` | (unset) | Path of the flag definition file                |
| `SetOfflinePollIntervalMs` | `FLAGD_OFFLINE_POLL_MS`          | 5000    | Interval, in milliseconds, for polling the file |

### Initialization

The file is read and validated when the provider is initialized. Initialization fails, and the
provider does not become ready, if:

- the path is empty, does not exist, is not a regular file, or cannot be read;
- the file does not have a `.json` extension (matched case-insensitively). Only JSON is supported;
- the file is empty or does not contain valid JSON;
- the content does not conform to the [flagd flag definition schema](https://flagd.dev/reference/flag-definitions/)
  (for example, a missing `flags` property or an unknown flag `state`);
- a flag's `defaultVariant` does not name one of its `variants`.

`flags` may be either an object keyed by flag key or an array of flags that each have a `key`
property. `{"flags": {}}` is a valid configuration with no flags.

If initialization fails, the provider does not keep watching the file; initialize the provider again
once the file has been fixed.

### Watching for changes

After a successful initialization, the file is polled every `SetOfflinePollIntervalMs`
milliseconds. When its modification time is newer than the last one seen, the file is read again:

- if the new content is valid, the flags are replaced;
- if it is not (for example, invalid JSON, an empty file or a schema violation), an error is logged
  and the provider keeps serving the last successfully loaded flags.

If the file disappears, the provider retries for about one second, so that a non-atomic replacement
(delete, then recreate) is picked up. If the file is still missing after that, or if the file
cannot be accessed for any other reason, an error is logged, the last loaded flags are kept and the
file is no longer watched.

> [!NOTE]
> Provider events (`PROVIDER_CONFIGURATION_CHANGED`, `PROVIDER_ERROR`) are not emitted yet for file
> changes.
