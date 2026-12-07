// Sleeps for argv[1] seconds under whatever name it's run as: a stand-in for a named program.
#include <unistd.h>

#include <cstdlib>

int main(int argc, char** argv) {
  ::sleep(argc > 1 ? static_cast<unsigned>(std::atoi(argv[1])) : 600);
}
