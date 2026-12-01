#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/rc/rc_objects_multiindex.hpp>
#include <hive/chain/detail/state/state_stamp_data_object_multiindex.hpp>
#include <hive/chain/external_storage/comment_rocksdb_objects_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_rc_and_volatile_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::rc_resource_param_index>(db, read_types));
    save(add_index_to_db<hive::chain::rc_pool_index>(db, read_types));
    save(add_index_to_db<hive::chain::rc_stats_index>(db, read_types));
    save(add_index_to_db<hive::chain::rc_direct_delegation_index>(db, read_types));
    save(add_index_to_db<hive::chain::rc_expired_delegation_index>(db, read_types));
    save(add_index_to_db<hive::chain::rc_usage_bucket_index>(db, read_types));
    save(add_index_to_db<hive::chain::state_stamp_data_index>(db, read_types));
    save(add_index_to_db<hive::chain::volatile_comment_index>(db, read_types));
  }
}
