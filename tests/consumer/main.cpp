#include <cppdatastream/cppdatastream.hpp>

#include <iostream>

int run();  // in other.cpp, so that the headers are included in two places

int main()
{
    std::cout << "cppdatastream " << CPPDATASTREAM_VERSION << '\n';
    return run() == 45 ? 0 : 1;
}
