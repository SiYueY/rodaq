from demo_errors import ServiceError


class Flow:
    def run(self, services):
        status, result = services.compute()
        if status:
            raise ServiceError(status)
        return result
