#include "events.h"
#include "amxinfo.h"
#include "hooks.h"
#include "main.h"
#include "errors.h"
#include "objects/stored_param.h"
#include "utils/optional.h"

#include <atomic>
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
	void invoke_post(AMX *amx, const std::vector<cell> &args, cell *retval, cell id);

	bool is_post() const
	{
		return (flags & 16) != 0;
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

std::atomic<size_t> events::total_post{0};

class event_list
{
	int nested_level = 0;
	std::vector<std::unique_ptr<event_info>> handlers;
	// handler_add_first during iteration, inserted when it ends
	std::vector<std::unique_ptr<event_info>> pending_front;
	size_t num_post = 0;

public:
	event_list() noexcept = default;

	event_list(event_list &&obj) noexcept : nested_level(obj.nested_level), handlers(std::move(obj.handlers)), pending_front(std::move(obj.pending_front)), num_post(obj.num_post)
	{
		obj.num_post = 0;
	}

	~event_list()
	{
		events::total_post -= num_post;
	}

	event_list &operator=(event_list &&obj) noexcept
	{
		if(this == &obj) return *this;
		nested_level = obj.nested_level;
		handlers = std::move(obj.handlers);
		pending_front = std::move(obj.pending_front);
		events::total_post -= num_post;
		num_post = obj.num_post;
		obj.num_post = 0;
		return *this;
	}

	std::vector<std::unique_ptr<event_info>>::iterator erase(std::vector<std::unique_ptr<event_info>>::iterator it)
	{
		if(*it && (*it)->is_post())
		{
			--num_post;
			--events::total_post;
		}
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

	bool has_post() const
	{
		return num_post > 0;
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
		if(obj->is_post())
		{
			++num_post;
			++events::total_post;
		}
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
				if(ptr->is_post())
				{
					--num_post;
					--events::total_post;
				}
				pending_front.erase(it);
				return true;
			}
		}
		return false;
	}

	void push_back(std::unique_ptr<event_info> &&obj)
	{
		if(obj->is_post())
		{
			++num_post;
			++events::total_post;
		}
		handlers.push_back(std::move(obj));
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

class amx_info : public amx::extra
{
public:
	// a deque, growing must not move lists being iterated
	std::deque<event_list> callback_handlers;
	std::unordered_map<int, event_list> callback_handlers_negative;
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

event_list *find_list(amx_info &info, int index)
{
	if(index >= 0)
	{
		auto &callback_handlers = info.callback_handlers;
		if(static_cast<size_t>(index) < callback_handlers.size())
		{
			return &callback_handlers[index];
		}
	}else{
		auto &callback_handlers_negative = info.callback_handlers_negative;
		auto it = callback_handlers_negative.find(index);
		if(it != callback_handlers_negative.end())
		{
			return &it->second;
		}
	}
	return nullptr;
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
		event_list *list;
		if(index >= 0)
		{
			auto &callback_handlers = info.callback_handlers;
			if(static_cast<size_t>(index) >= callback_handlers.size())
			{
				callback_handlers.resize(index + 1);
			}
			list = &callback_handlers[index];
		}else{
			// a negative index may be provided by some plugins
			list = &info.callback_handlers_negative[index];
		}
		auto ptr = std::unique_ptr<event_info>(new event_info(flags, amx, function, format, params, numargs));
		cell id = reinterpret_cast<cell>(ptr.get());
		if(flags & 8)
		{
			list->push_front(std::move(ptr));
		}else{
			list->push_back(std::move(ptr));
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
			int index = hit->second;
			event_list *list;
			if(index >= 0)
			{
				list = &info.callback_handlers[index];
			}else{
				list = &info.callback_handlers_negative[index];
			}
			handler_ids.erase(hit);
			return list->remove(ptr);
		}
		return false;
	}

	bool invoke_callbacks(AMX *amx, int index, cell *retval, bool *post, std::vector<cell> *args)
	{
		amx::object obj;
		auto &info = get_info(amx, obj);
		event_list *list = nullptr;
		if(index >= 0)
		{
			auto &callback_handlers = info.callback_handlers;
			if(static_cast<size_t>(index) < callback_handlers.size())
			{
				list = &callback_handlers[index];
			}
		}else{
			auto &callback_handlers_negative = info.callback_handlers_negative;
			auto it = callback_handlers_negative.find(index);
			if(it != callback_handlers_negative.end())
			{
				list = &it->second;
			}
		}
		if(list)
		{
			event_list::level_guard guard(*list);
			auto size = list->size();
			for(size_t i = 0; i < size; i++)
			{
				auto &handler = (*list)[i];
				if(handler && !handler->is_post())
				{
					if(handler->invoke(amx, retval, reinterpret_cast<cell>(handler.get())))
					{
						return true;
					}
				}
			}
		}

		if(post && list && list->has_post())
		{
			*post = true;
			// after handler_args handlers changed them
			int params = amx->paramcount;
			if(args && params > 0 && params * sizeof(cell) <= static_cast<ucell>(amx->stp - amx->stk))
			{
				auto stk = reinterpret_cast<cell*>(amx_GetData(amx) + amx->stk);
				args->assign(stk, stk + params);
			}
		}

		int number;
		amx_NumPublicsOrig(amx, &number);
		index -= number;

		if(index >= 0 && static_cast<size_t>(index) < info.custom_callbacks.size())
		{
			info.custom_callbacks[index].invoke(amx, retval);
			return true;
		}

		return false;
	}

	void invoke_post_callbacks(AMX *amx, int index, const std::vector<cell> &args, cell *retval)
	{
		amx::object obj;
		auto list = find_list(get_info(amx, obj), index);
		if(!list) return;
		event_list::level_guard guard(*list);
		auto size = list->size();
		for(size_t i = 0; i < size; i++)
		{
			auto &handler = (*list)[i];
			if(handler && handler->is_post())
			{
				handler->invoke_post(amx, args, retval, reinterpret_cast<cell>(handler.get()));
			}
		}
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

	if(params < 0)
	{
		logprintf("[PawnPlus] Error: AMX parameter count is negative (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return false;
	}else if(params * sizeof(cell) > static_cast<ucell>(amx->stp - amx->stk))
	{
		logprintf("[PawnPlus] Error: AMX parameter count is out of range (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return false;
	}

	cell flags = this->flags;

	std::vector<cell> oldargs;
	if(!(flags & 2))
	{
		cell *stk = reinterpret_cast<cell*>(amx_GetData(amx) + amx->stk);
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

// errors are reported but not propagated, like in pre handlers
void event_info::invoke_post(AMX *amx, const std::vector<cell> &args, cell *retval, cell id)
{
	int index;
	if(!handler_index(amx, index)) return;

	cell old_stk = amx->stk, old_hea = amx->hea;
	int old_paramcount = amx->paramcount, old_error = amx->error;
	amx->paramcount = 0;
	try{
		for(auto it = args.rbegin(); it != args.rend(); it++)
		{
			amx_Push(amx, *it);
		}

		cell *retarg = nullptr;
		if(flags & 1)
		{
			cell retaddr;
			amx_AllotSafe(amx, 1, &retaddr, &retarg);
			amx_Push(amx, retaddr);
			*retarg = retval ? *retval : 0;
		}

		for(auto it = arg_values.rbegin(); it != arg_values.rend(); it++)
		{
			it->push(amx, id);
		}

		cell ignored;
		int err = amx_Exec(amx, &ignored, index);
		if(err != AMX_ERR_NONE)
		{
			logprintf("[PawnPlus] Callback handler %s failed (error %d: %s).", handler.c_str(), err, amx::StrError(err));
		}else if(retarg && retval)
		{
			*retval = *retarg;
		}
	}catch(const errors::amx_error &err)
	{
		logprintf("[PawnPlus] Callback handler %s could not be called (error %d).", handler.c_str(), err.code);
	}
	amx->stk = old_stk;
	amx->hea = old_hea;
	amx->paramcount = old_paramcount;
	amx->error = old_error;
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

	if(params < 0)
	{
		logprintf("[PawnPlus] Error: AMX parameter count is negative (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return;
	}else if(params * sizeof(cell) > static_cast<ucell>(amx->stp - amx->stk))
	{
		logprintf("[PawnPlus] Error: AMX parameter count is out of range (%d).", params);
		amx_RaiseError(amx, AMX_ERR_MEMACCESS);
		return;
	}

	amx->paramcount = 0;

	cell *stk = reinterpret_cast<cell*>(amx_GetData(amx) + amx->stk);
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
