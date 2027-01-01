#ifndef DEMO_FLOW_AUTHOR_HPP_
#define DEMO_FLOW_AUTHOR_HPP_
#include <demo/views.hpp>
class Flow {
public:
  int64_t run(demo::Input input) const { return input.compute(); }
};
#endif
