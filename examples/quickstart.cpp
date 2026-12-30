/// The smallest useful pipeline: a source, a stage and a sink, each on its own thread.

#include <cppdatastream/cppdatastream.hpp>

#include <iomanip>
#include <iostream>
#include <vector>

namespace cds = cppdatastream;

using Samples = std::vector<float>;

/// A stage with state: adds up everything it receives.
struct Sum
{
    using In = Samples;
    double total{0};

    void process(cds::Block<Samples> block)
    {
        for(const float x : *block) total += x;
    }
};

int main()
{
    cds::Pipeline pipeline;

    const auto ones = pipeline.source("ones", cds::source<Samples>([blocks = 0](cds::Output<Samples>& out) mutable {
                                          out.push(Samples(4096, 1.0F));
                                          return ++blocks < 10'000 ? cds::Flow::Continue : cds::Flow::End;
                                      }));
    const auto twice = pipeline.stage("double", cds::map<Samples>([](cds::Block<Samples> block) {
                                          // No copy: nobody else holds this block.
                                          for(float& x : block.makeMut()) x *= 2;
                                          return block;
                                      }));
    const auto sum = pipeline.stage("sum", Sum{});

    pipeline.connect(ones, twice);
    pipeline.connect(twice, sum);
    pipeline.start();
    pipeline.wait();

    std::cout << std::fixed << std::setprecision(0)
              << "sum = " << pipeline.with(sum, [](const Sum& s) { return s.total; }) << '\n'
              << pipeline.snapshot();
}
