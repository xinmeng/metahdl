"""Wire protocol constants and the RPC error type."""

PROTOCOL_VERSION = 1

ERROR_INVALID_PARAMS = "invalid_params"
ERROR_NOT_FOUND = "not_found"
ERROR_UNAVAILABLE = "unavailable"
ERROR_EVAL_DISABLED = "eval_disabled"
ERROR_INTERNAL = "internal"


class RpcError(Exception):
    def __init__(self, code, message):
        super().__init__(message)
        self.code = code
        self.message = message
