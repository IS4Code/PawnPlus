#ifndef EVENTS_H_INCLUDED
#define EVENTS_H_INCLUDED

#include "expressions.h"
#include "sdk/amx/amx.h"

#include <atomic>
#include <vector>

namespace events
{
	int register_callback(const char *callback, cell flags, AMX *amx, const char *function, const char *format, const cell *params, int numargs);
	bool remove_callback(AMX *amx, cell id);
	bool invoke_callbacks(AMX *amx, int index, cell *retval, bool *post = nullptr, std::vector<cell> *args = nullptr);
	extern std::atomic<size_t> total_post;

	inline bool any_post_callbacks()
	{
		return total_post.load(std::memory_order_relaxed) != 0;
	}

	void invoke_post_callbacks(AMX *amx, int index, const std::vector<cell> &args, cell *retval);

	int new_callback(const char *callback, AMX *amx, expression_ptr &&default_action);
	int find_callback(AMX *amx, const char *callback);
	const char *callback_name(AMX *amx, int index);
	int num_callbacks(AMX *amx);
	void name_length(AMX *amx, int &length);
}

#endif
