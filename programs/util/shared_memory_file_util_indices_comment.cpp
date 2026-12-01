#include <hive/chain/hive_fwd.hpp>

#include "shared_memory_file_util_indices.hpp"

#include <hive/chain/detail/state/block_summary_object_multiindex.hpp>
#include <hive/chain/detail/state/comment_object_multiindex.hpp>
#include <hive/chain/detail/state/dhf_objects_multiindex.hpp>

namespace shared_memory_file_util
{
  void add_comment_indices(chainbase::database &db, hive::chain::util::decoded_types_data_storage &read_types, const index_name_saver &save)
  {
    save(add_index_to_db<hive::chain::block_summary_index>(db, read_types));
    save(add_index_to_db<hive::chain::comment_vote_index>(db, read_types));
    save(add_index_to_db<hive::chain::comment_index>(db, read_types));
    save(add_index_to_db<hive::chain::comment_cashout_index>(db, read_types));
    save(add_index_to_db<hive::chain::comment_cashout_ex_index>(db, read_types));
    save(add_index_to_db<hive::chain::proposal_index>(db, read_types));
    save(add_index_to_db<hive::chain::proposal_vote_index>(db, read_types));
  }
}
