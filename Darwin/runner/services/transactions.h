#pragma once

#include <xpc/xpc.h>

// Begins a transaction for a request that expects a reply. It ends once the reply is sent or both are gone.
void darwin_transaction_attach(xpc_object_t request);
