#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/detail/state/transaction_object_multiindex.hpp>
#include <hive/chain/detail/state/witness_objects_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_transaction_and_witness_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::transaction_index>(db, read_types));
    save(add_index_to_db<hive::chain::witness_index>(db, read_types));
    save(add_index_to_db<hive::chain::witness_vote_index>(db, read_types));
    save(add_index_to_db<hive::chain::witness_schedule_index>(db, read_types));
  }
}
