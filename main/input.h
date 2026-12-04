#ifndef INPUT_H_
#define INPUT_H_

#include "esp_err.h"
#include "soc/gpio_num.h"

esp_err_t input_init(void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void));
esp_err_t input_add_display_button(gpio_num_t gpio, void (*button_short_clicked_cb)(void), void (*button_long_pressed_cb)(void));

#endif /* INPUT_H_ */
