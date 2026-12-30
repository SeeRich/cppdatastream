#include <cppdatastream/cppdatastream.hpp>

namespace cds = cppdatastream;

int run()
{
    int sum = 0;
    cds::Pipeline pipeline;
    auto input = pipeline.inlet<int>("input");
    pipeline.connect(input, pipeline.stage("sum", cds::sink<int>([&sum](cds::Block<int> x) { sum += *x; })));
    pipeline.start();
    for(int i = 0; i < 10; ++i)
        if(!input.push(i))
            return -1;
    input.finish();
    pipeline.wait();
    return sum;
}
