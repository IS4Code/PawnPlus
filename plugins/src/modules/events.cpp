#include "events.h"
#include "amxinfo.h"
#include "hooks.h"
#include "main.h"
#include "errors.h"
#include "objects/stored_param.h"
#include "utils/optional.h"

#include <cstring>
#include <deque>
#include <memory>
#include <vector>
#include <unordered_map>

class event_info
{
	cell flags;
	std::vector<stored_param> arg_values;
	std::string handler;
	aux::optional<int> index;
	bool handler_index(AMX *amx, int &index);

public:
	event_info(cell flags, AMX *amx, const char *function, const char *format, const cell *args, size_t numargs);
	bool invoke(AMX *amx, cell *retval, cell id);

	bool is_post() const
	{
		return (flags & 16) != 0;
	}

	bool base_unhandled() const
	{
		return (flags & 32) != 0;
	}
};

class callback_info
{
	expression_ptr action;

public:
	std::string name;

	callback_info(expression_ptr &&action, const std::string &name) : action(std::move(action)), name(name)
	{

	}

	void invoke(AMX *amx, cell *retval);
};

class event_list
{
	int nested_level = 0;
	std::vector<std::unique_ptr<event_info>> handlers;
	// handler_add_first during iteration, inserted when it ends
	std::vector<std::unique_ptr<event_info>> pending_front;


public:
	event_list() noexcept = default;

	event_list(event_list &&obj) noexcept : nested_level(obj.nested_level), handlers(std::move(obj.handlers)), pending_front(std::move(obj.pending_front))
	{

	}

	event_list &operator=(event_list &&obj) noexcept
	{
		nested_level = obj.nested_level;
		handlers = std::move(obj.handlers);
		pending_front = std::move(obj.pending_front);
		return *this;
	}

	std::vector<std::unique_ptr<event_info>>::iterator erase(std::vector<std::unique_ptr<event_info>>::iterator it)
	{
		if(nested_level == 0)
		{
			return handlers.erase(it);
		}else{
			*it = nullptr;
			return ++it;
		}
	}

	std::unique_ptr<event_info> &operator[](size_t index)
	{
		return handlers[index];
	}

	size_t size() const
	{
		return handlers.size();
	}

	std::vector<std::unique_ptr<event_info>>::iterator begin()
	{
		return handlers.begin();
	}

	std::vector<std::unique_ptr<event_info>>::iterator end()
	{
		return handlers.end();
	}

	void push_front(std::unique_ptr<event_info> &&obj)
	{
		if(nested_level == 0)
		{
			handlers.insert(handlers.begin(), std::move(obj));
		}else{
			pending_front.push_back(std::move(obj));
		}
	}

	bool remove(event_info *ptr)
	{
		for(auto it = handlers.begin(); it != handlers.end(); it++)
		{
			if(it->get() == ptr)
			{
				erase(it);
				return true;
			}
		}
		for(auto it = pending_front.begin(); it != pending_front.end(); it++)
		{
			if(it->get() == ptr)
			{
				pending_front.erase(it);
				return true;
			}
		}
		return false;
	}

	void push_back(std::unique_ptr<event_info> &&obj)
	{
		handlers.push_back(std::move(obj));
	}

	bool invoke(AMX *amx, cell *retval, bool base_handled = false)
	{
		level_guard guard(*this);
		auto size = handlers.size();
		for(size_t i = 0; i < size; i++)
		{
			auto &handler = handlers[i];
			if(handler && (!base_handled || handler->base_unhandled()))
			{
				if(handler->invoke(amx, retval, reinterpret_cast<cell>(handler.get())))
				{
					return true;
				}
			}
		}
		return false;
	}

	class level_guard
	{
		event_list &list;

	public:
		level_guard(event_list &list) : list(list)
		{
			++list.nested_level;
		}

		level_guard(const level_guard&) = delete;

		level_guard &operator=(const level_guard&) = delete;

		~level_guard()
		{
			if(--list.nested_level == 0)
			{
				list.handlers.erase(std::remove_if(std::make_move_iterator(list.handlers.begin()), std::make_move_iterator(list.handlers.end()), [](const std::unique_ptr<event_info> &ptr)
				{
					return ptr == nullptr;
				}).base(), list.handlers.end());
				for(auto &ptr : list.pending_front)
				{
					list.handlers.insert(list.handlers.begin(), std::move(ptr));
				}
				list.pending_front.clear();
			}
		}
	};
};

class event_lists
{
	std::deque<event_list> lists;
	std::unordered_map<int, event_list> lists_negative;

public:
	event_list *find(int index)
	{
		if(index >= 0)
		{
			if(static_cast<size_t>(index) < lists.size())
			{
				return &lists[index];
			}
		}else{
			auto it = lists_negative.find(index);
			if(it != lists_negative.end())
			{
				return &it->second;
			}
		}
		return nullptr;
	}

	event_list &get(int index)
	{
		if(index >= 0)
		{
			if(static_cast<size_t>(index) >= lists.size())
			{
				lists.resize(index + 1);
			}
			return lists[index];
		}else{
			return lists_negative[index];
		}
	}
};

class amx_info : public amx::extra
{
public:
	event_lists callback_handlers;
	event_lists callback_handlers_post;
	std::unordered_map<cell, int> handler_ids;

	std::vector<callback_info> custom_callbacks;
	std::unordered_map<std::string, int> custom_callbacks_map;
	int name_length = 0;

	amx_info(AMX *amx) : amx::extra(amx)
	{

	}
};

amx_info &get_info(AMX *amx, amx::object &obj)
{
	obj = amx::load_lock(amx);
	return obj->get_extra<amx_info>();
}

namespace events
{
	int register_callback(const char *callback, cell flags, AMX *amx, const char *function, const char *format, const cell *params, int numargs)
	{
		amx::object obj;
		int index;
		if(amx_FindPublicSafe(amx, callback, &index) != AMX_ERR_NONE)
		{
			amx_FormalError(errors::func_not_found, "public", callback);
		}
		auto &info = get_info(amx, obj);
		auto &list = (flags & 16 ? info.callback_handlers_post : info.callback_handlers).get(index);
		auto ptr = std::unique_ptr<event_info>(new event_info(flags, amx, function, format, params, numargs));
		cell id = reinterpret_cast<cell>(ptr.get());
		if(flags & 8)
		{
			list.push_front(std::move(ptr));
		}else{
			list.push_back(std::move(ptr));
		}
		info.handler_ids[id] = index;
		return id;
	}

	bool remove_callback(AMX *amx, cell id)
	{
		amx::object obj;
		auto &info = get_info(amx, obj);
		auto &handler_ids = info.handler_ids;
		auto ptr = reinterpret_cast<event_info*>(id);
		auto hit = handler_ids.find(id);
		if(hit != handler_ids.end())
		{
			auto list = (ptr->is_post() ? info.callback_handlers_post : info.callback_handlers).find(hit->second);
			handler_ids.erase(hit);
			return list && list->remove(ptr);
		}
		return false;
	}

	bool invoke_callbacks(AMX *amx, int index, cell *retval, bool post, const std::vector<cell> *args)
	{
		amx::object obj;
		auto &info = get_info(amx, obj);
		if(auto list = (post ? info.callback_handlers_post : info.callback_handlers).find(index))
		{
			bool base_handled = post && retval && *retval != 0;
			if(args)
			{
				// custom stack arguments
				amx::guard guard(amx);
				amx->paramcount = 0;
				for(auto it = args->rbegin(); it != args->rend(); it++)
				{
					amx_Push(amx, *it);
				}
				if(list->invoke(amx, retval, base_handled))
				{
					return true;
				}
			}else if(list->invoke(amx, retval, base_handled))
			{
				return true;
			}
		}

		if(post)
		{
			return false;
		}

		int number;
		amx_NumPublicsOrig(amx, &number);
		int custom_index = index - number;

		if(custom_index >= 0 && static_cast<size_t>(custom_index) < info.custom_callbacks.size())
		{
			std::vector<cell> post_args;
			cell post_retval = 0;
			bool has_post = has_post_callbacks(amx, index);
			if(has_post)
			{
				if(auto args = amx_GetArgs(amx))
				{
					post_args.assign(args, args + amx->paramcount);
				}
				if(!retval)
				{
					// result is needed
					retval = &post_retval;
				}
			}
			info.custom_callbacks[custom_index].invoke(amx, retval);
			if(has_post)
			{
				invoke_callbacks(amx, index, retval, true, &post_args);
			}
			return true;
		}

		return false;
	}

	bool has_post_callbacks(AMX *amx, int index)
	{
		amx::object obj;
		auto list = get_info(amx, obj).callback_handlers_post.find(index);
		return list && list->size() > 0;
	}
}

event_info::event_info(cell flags, AMX *amx, const char *function, const char *format, const cell *args, size_t numargs)
	: flags(flags), handler(function)
{
	if(format != nullptr)
	{
		size_t argi = -1;
		size_t len = std::strlen(format);
		for(size_t i = 0; i < len; i++)
		{
			arg_values.push_back(stored_param::create(amx, format[i], args, argi, numargs));
		}
	}
}

bool event_info::handler_index(AMX *amx, int &index)
{
	if(this->index.has_value())
	{
		index = this->index.value();

		char *funcname = amx_NameBuffer(amx);

		if(amx_GetPublic(amx, index, funcname) == AMX_ERR_NONE && !std::strcmp(handler.c_str(), funcname))
		{
			return true;
		}else if(amx_FindPublicSafe(amx, handler.c_str(), &index) == AMX_ERR_NONE)
		{
			this->index = index;
			return true;
		}
	}else if(amx_FindPublicSafe(amx, handler.c_str(), &index) == AMX_ERR_NONE)
	{
		this->index = index;
		return true;
	}
	logwarn(amx, "[PawnPlus] Callback handler %s was not found.", handler.c_str());
	return false;
}

bool event_info::invoke(AMX *amx, cell *retval, cell id)
{
	int index;
	if(!handler_index(amx, index)) return false;

	int params = amx->paramcount;
	cell *stk = amx_GetArgs(amx);

	if(!stk)
	{
		logprintf(params < 0 ? "[PawnPlus] Error: AMX parameter count is negative (%d)." : "[PawnPlus] Error: AMX parameter count is out of range (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return false;
	}

	cell flags = this->flags;

	std::vector<cell> oldargs;
	if(!(flags & 2))
	{
		oldargs = {stk, stk + params};
	}

	cell handled, *retarg;
	int err;
	try{
		amx::guard guard(amx);

		retarg = nullptr;
		if(flags & 1)
		{
			cell retaddr;
			amx_AllotSafe(amx, 1, &retaddr, &retarg);
			amx_Push(amx, retaddr);
			if(retval)
			{
				*retarg = *retval;
			}
		}

		for(auto it = arg_values.rbegin(); it != arg_values.rend(); it++)
		{
			it->push(amx, id);
		}

		handled = 0;
		err = amx_Exec(amx, &handled, index);
		if(flags & 4)
		{
			if (handled < 0)
			{
				handled = ~handled;
			}
			else
			{
				handled = 0;
			}
		}
		if(handled || !(flags & 2))
		{
			guard.paramcount = amx->paramcount;
			guard.stk = amx->stk;
		}
	}catch(const errors::amx_error &err)
	{
		amx_RaiseError(amx, err.code);
		return false;
	}

	if(!handled && !(flags & 2))
	{
		for(auto it = oldargs.rbegin(); it != oldargs.rend(); it++)
		{
			amx_Push(amx, *it);
		}
	}

	if(err) amx_RaiseError(amx, err);

	if(handled)
	{
		if(retval)
		{
			if(retarg)
			{
				*retval = *retarg;
			}else{
				*retval = handled;
			}
		}
		return true;
	}
	return false;
}

int events::new_callback(const char *callback, AMX *amx, expression_ptr &&default_action)
{
	int index;
	if(amx_FindPublicSafe(amx, callback, &index) == AMX_ERR_NONE)
	{
		return index;
	}
	amx::object obj;
	auto &info = get_info(amx, obj);
	std::string name(callback);
	if(name.size() > static_cast<size_t>(info.name_length))
	{
		info.name_length = name.size();
	}
	info.custom_callbacks.emplace_back(std::move(default_action), name);
	amx_NumPublics(amx, &index);
	info.custom_callbacks_map[std::move(name)] = index - 1;
	return index - 1;
}

int events::num_callbacks(AMX *amx)
{
	amx::object obj;
	auto &info = get_info(amx, obj);
	return info.custom_callbacks.size();
}

int events::find_callback(AMX *amx, const char *callback)
{
	amx::object obj;
	auto &info = get_info(amx, obj);
	auto it = info.custom_callbacks_map.find(callback);
	if(it != info.custom_callbacks_map.end())
	{
		return it->second;
	}
	return -1;
}

const char *events::callback_name(AMX *amx, int index)
{
	int number;
	amx_NumPublicsOrig(amx, &number);
	index -= number;
	if(index < 0)
	{
		return nullptr;
	}
	amx::object obj;
	auto &info = get_info(amx, obj);
	if(static_cast<size_t>(index) >= info.custom_callbacks.size())
	{
		return nullptr;
	}
	return info.custom_callbacks[index].name.c_str();
}

void events::name_length(AMX *amx, int &length)
{
	amx::object obj;
	auto &info = get_info(amx, obj);
	if(info.name_length > length)
	{
		length = info.name_length;
	}
}

void callback_info::invoke(AMX *amx, cell *retval)
{
	int params = amx->paramcount;
	cell *stk = amx_GetArgs(amx);

	if(!stk)
	{
		logprintf(params < 0 ? "[PawnPlus] Error: AMX parameter count is negative (%d)." : "[PawnPlus] Error: AMX parameter count is out of range (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return;
	}

	amx->paramcount = 0;
	amx->stk += params * sizeof(cell);

	if(!action)
	{
		amx_RaiseError(amx, AMX_ERR_NOTFOUND);
		return;
	}

	expression::args_type args;
	args.reserve(params);
	std::vector<dyn_object> args_cont;
	args_cont.reserve(params);
	for(int i = 0; i < params; i++)
	{
		args_cont.emplace_back(stk[i], tags::find_tag(tags::tag_cell));
		args.push_back(std::cref(args_cont.back()));
	}

	amx::guard guard(amx);
	try{
		auto result = action->execute(args, expression::exec_info(amx));
		if(retval)
		{
			if(!result.is_null() && result.array_size() > 0)
			{
				*retval = result.get_cell(0);
			}else{
				*retval = 0;
			}
		}
	}catch(const errors::native_error &err)
	{
		logprintf("[PawnPlus] Unhandled error in custom callback %s: %s", name.c_str(), err.message.c_str());
	}catch(const errors::amx_error &err)
	{
		amx_RaiseError(amx, err.code);
	}
}
