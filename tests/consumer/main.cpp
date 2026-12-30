#include <cppdatastream/cppdatastream.hpp>

#include <iostream>

int run();  // in other.cpp, so that the headers are included in two places

int main()
{
    std::cout << "cppdatastream " << cppdatastream::version() << '\n';
    return run() == 45 ? 0 : 1;
}
