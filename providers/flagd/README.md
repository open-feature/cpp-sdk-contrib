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

| Option                     | Environment variable             | Default | Description                      |
| -------------------------- | -------------------------------- | ------- | -------------------------------- |
| `SetOfflineFlagSourcePath` | `FLAGD_OFFLINE_FLAG_SOURCE_PATH` | (unset) | Path of the flag definition file |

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
