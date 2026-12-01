#include "ui/photo_viewer.h"

#include <iostream>
#include <stdexcept>

namespace {
void require(bool condition, const char *reason)
{
    if (!condition) throw std::runtime_error(reason);
}
}

int main()
{
    try {
        qq::ui::PhotoClick click;
        require(!click.press(1, 1000, 20, 20), "single click opened a photo");
        require(click.press(1, 1200, 24, 22), "double click did not open the photo");
        require(!click.press(1, 1240, 24, 22), "consumed click opened the photo again");
        require(!click.press(2, 1320, 24, 22), "different photos counted as a double click");
        require(!click.press(2, 1350, 48, 22), "distant click counted as a double click");
        require(!click.press(2, 1800, 48, 22), "slow click counted as a double click");
        click = {};
        require(!click.press(2, 0xfffffffe, 20, 20) && click.press(2, 20, 20, 20),
                "wrapping X11 timestamps broke double click");
        using qq::ui::fitPhoto;
        using qq::ui::PhotoSize;
        require(fitPhoto(1920, 1080, 800, 400) == PhotoSize{711, 400},
                "landscape photo did not fit or keep its aspect ratio");
        require(fitPhoto(1000, 2000, 800, 400) == PhotoSize{200, 400},
                "portrait photo did not fit");
        require(fitPhoto(40, 30, 800, 400) == PhotoSize{40, 30},
                "viewer upscaled a small photo");
        require(fitPhoto(0, 30, 800, 400) == PhotoSize{0, 0}, "invalid image dimensions accepted");
    } catch (const std::exception &error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    return 0;
}
