#ifndef EXEC_H_INCLUDED
#define EXEC_H_INCLUDED

#include <vector>
#include "objects/reset.h"
#include "sdk/amx/amx.h"

extern int maxRecursionLevel;

extern bool enableExecHook;

int AMXAPI amx_ExecContext(AMX *amx, cell *retval, int index, bool restore, amx::reset *reset, bool forked = false, bool *post = nullptr, std::vector<cell> *args = nullptr);
int AMXAPI amx_ExecPublic(AMX *amx, cell *retval, int index, bool restore, amx::reset *reset);

// Holds the original code of the program (i.e. before relocation)
struct amx_code_info : public amx::extra
{
	std::unique_ptr<unsigned char[]> code;

	amx_code_info(AMX *amx);
};

#endif

