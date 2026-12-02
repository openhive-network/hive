#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/detail/state/account_object_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_account_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::account_index>(db, read_types));
    save(add_index_to_db<hive::chain::owner_authority_history_index>(db, read_types));
    save(add_index_to_db<hive::chain::account_authority_index>(db, read_types));
    save(add_index_to_db<hive::chain::vesting_delegation_index>(db, read_types));
    save(add_index_to_db<hive::chain::vesting_delegation_expiration_index>(db, read_types));
    save(add_index_to_db<hive::chain::account_recovery_request_index>(db, read_types));
    save(add_index_to_db<hive::chain::change_recovery_account_request_index>(db, read_types));
  }
}
