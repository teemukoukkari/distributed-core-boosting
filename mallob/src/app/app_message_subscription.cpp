
#include "app_message_subscription.hpp"

ctx_id_t AppMessageSubscription::_running_ctx_id {1};
std::recursive_mutex AppMessageSubscription::_table_mutex;