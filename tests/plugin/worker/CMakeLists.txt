plugin_add_library(worker INTERFACE Media::AsyncService CLASS Worker HEADER ../faults/worker.hpp)
target_link_libraries(worker PRIVATE Threads::Threads)
rodaq_enable_quality(worker)
