#ifndef CRADLE_PLUGINS_POOL_AWS_AWS_POOL_CONFIG_KEYS_H
#define CRADLE_PLUGINS_POOL_AWS_AWS_POOL_CONFIG_KEYS_H

#include <string>

namespace cradle {

// The config keys of the AWS pool library. CRADLE names the keys. The
// deployment supplies the values. No key holds a secret. The pool/* keys
// belong to the inner library, thus this struct does not declare them.
struct aws_pool_config_keys
{
    // The identifier of the deployment region. Necessary.
    inline static std::string const REGION{"aws/region"};

    // The identifiers of the remote CAS, of the remote action cache, and of
    // the authoritative job store. The job store holds the job records, the
    // in-flight index, and the tracker lists. Necessary.
    inline static std::string const CAS_RESOURCE{"aws/cas_resource"};
    inline static std::string const AC_RESOURCE{"aws/ac_resource"};
    inline static std::string const MUTABLE_RESOURCE{"aws/mutable_resource"};

    // The identifier of the dispatch mechanism, for example a managed queue.
    // Necessary.
    inline static std::string const DISPATCH_RESOURCE{"aws/dispatch_resource"};

    // An optional endpoint override, for a local test or an emulator. It is
    // absent in a normal deployment.
    inline static std::string const ENDPOINT_OVERRIDE{"aws/endpoint_override"};

    // The selected credential source: "default" or "profile". Optional. When
    // absent, the source is "default".
    inline static std::string const CREDENTIAL_SOURCE{"aws/credential_source"};

    // The name of the credential profile. This is a name, not a secret. It
    // is necessary when the credential source is "profile".
    inline static std::string const CREDENTIAL_PROFILE{
        "aws/credential_profile"};

    // The stable identity of this client. Valid characters: A-Z, a-z, 0-9,
    // "_", and "-".
    inline static std::string const CLIENT_ID{"aws/client_id"};

    // The prefix of the name of the status channel. The name is the prefix
    // and the client id. Necessary. The value applies to the full
    // deployment: all clients of one deployment must use the same value.
    inline static std::string const STATUS_QUEUE_PREFIX{
        "aws/status_queue_prefix"};

    // The name of the durable local mutable-store instance of the mirror.
    // Optional.
    inline static std::string const MIRROR_STORE{"aws/mirror_store"};

    // The settings of the status sync component, in seconds or hours.
    // Optional. The receive wait must be in the range 1 to 20 seconds.
    inline static std::string const STALENESS_WINDOW_S{
        "aws/staleness_window_s"};
    inline static std::string const OFFLINE_WINDOW_H{"aws/offline_window_h"};
    inline static std::string const RESYNC_BOUND_S{"aws/resync_bound_s"};
    inline static std::string const RECEIVE_WAIT_S{"aws/receive_wait_s"};
    inline static std::string const RECONCILE_INTERVAL_S{
        "aws/reconcile_interval_s"};
    inline static std::string const RECONCILE_BATCH_MAX{
        "aws/reconcile_batch_max"};

    // The settings of the stale-entry rule. Optional. When set, the
    // in-flight age limit must be 13 hours or more.
    inline static std::string const RECORD_GRACE_PERIOD_S{
        "aws/record_grace_period_s"};
    inline static std::string const INFLIGHT_STALE_AFTER_H{
        "aws/inflight_stale_after_h"};
};

// The pool/factory value that selects the AWS pool. This value is in the AWS
// pool library, with the dispatcher that recognizes it. It is not in the
// pool config values of the inner library.
struct aws_pool_config_values
{
    inline static std::string const AWS_POOL{"aws_pool"};
};

} // namespace cradle

#endif
