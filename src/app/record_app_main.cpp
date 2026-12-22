#include "nodes/RecordAppPipeline.hpp"

#include <cstdio>
#include <cstring>

int main(int argc, char **argv)
{
    const char *config_path = "config/min_demo.conf";

    if (argc > 1) {
        if ((std::strcmp(argv[1], "-c") == 0 || std::strcmp(argv[1], "--config") == 0) && argc > 2) {
            config_path = argv[2];
        } else {
            std::fprintf(stderr, "usage: %s [-c config/min_demo.conf]\n", argv[0]);
            return 1;
        }
    }

    return nodes::runRecordAppPipeline(config_path);
}
