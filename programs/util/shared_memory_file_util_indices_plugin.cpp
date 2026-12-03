#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/plugins/account_by_key/account_by_key_objects_multiindex.hpp>
#include <hive/plugins/account_history_rocksdb/account_history_rocksdb_objects_multiindex.hpp>
#include <hive/plugins/block_log_info/block_log_info_objects_multiindex.hpp>
#include <hive/plugins/market_history/market_history_objects_multiindex.hpp>
#include <hive/plugins/reputation/reputation_objects_multiindex.hpp>
#include <hive/plugins/transaction_status/transaction_status_objects_multiindex.hpp>
#include <hive/plugins/metadata/metadata_objects_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_plugin_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::plugins::account_by_key::key_lookup_index>(db, read_types));
    save(add_index_to_db<hive::plugins::account_history_rocksdb::volatile_operation_index>(db, read_types));
    save(add_index_to_db<hive::plugins::block_log_info::block_log_hash_state_index>(db, read_types));
    save(add_index_to_db<hive::plugins::block_log_info::block_log_pending_message_index>(db, read_types));
    save(add_index_to_db<hive::plugins::market_history::bucket_index>(db, read_types));
    save(add_index_to_db<hive::plugins::market_history::order_history_index>(db, read_types));
    save(add_index_to_db<hive::plugins::reputation::reputation_index>(db, read_types));
    save(add_index_to_db<hive::plugins::transaction_status::transaction_status_index>(db, read_types));
    save(add_index_to_db<hive::plugins::transaction_status::transaction_status_block_index>(db, read_types));
    save(add_index_to_db<hive::plugins::metadata::account_metadata_index>(db, read_types));
  }
}
