#include <arch/keyboard.h>
#include <arch/io.h>
#include <arch/vga.h>
#include <arch/idt.h>
#include <arch/spinlock.h>

char kbd_buffer[KBD_BUFFER_SIZE];
int kbd_buffer_head = 0;
int kbd_buffer_tail = 0;

/*
 * The IRQ handler (producer) and a reader on another CPU (sys_read)
 * share the ring.  irqsave because the handler runs on the same CPU as
 * an interrupted reader.
 */
static spinlock_t kbd_lock;

/* Modifier state */
static int shift_pressed = 0;
static int ctrl_pressed = 0;
static int alt_pressed = 0;
static int caps_lock = 0;

void kbd_putc(char c)
{
    uint32_t flags;
    spin_lock_irqsave(&kbd_lock, &flags);

    const int next = (kbd_buffer_head + 1) % KBD_BUFFER_SIZE;
    if (next != kbd_buffer_tail)
    {
        kbd_buffer[kbd_buffer_head] = c;
        kbd_buffer_head = next;
    }

    spin_unlock_irqrestore(&kbd_lock, flags);
}

char kbd_getchar(void)
{
    uint32_t flags;
    spin_lock_irqsave(&kbd_lock, &flags);

    char c = 0;
    if (kbd_buffer_head != kbd_buffer_tail)
    {
        c = kbd_buffer[kbd_buffer_tail];
        kbd_buffer_tail = (kbd_buffer_tail + 1) % KBD_BUFFER_SIZE;
    }

    spin_unlock_irqrestore(&kbd_lock, flags);
    return c;
}

/* Unshifted scancode set 1 -> ASCII */
static const char kbd_us_map[128] = {
    0, 27, '1','2','3','4','5','6','7','8','9','0','-','=','\b','\t',
    'q','w','e','r','t','y','u','i','o','p','[',']','\n', 0,
    'a','s','d','f','g','h','j','k','l',';','\'','`', 0, '\\',
    'z','x','c','v','b','n','m',',','.','/', 0, '*', 0, ' ',
    0,0,0,0,0,0,0,0,0,0,0,0,0, '0',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

/* Shifted variants */
static const char kbd_us_map_shift[128] = {
    0, 27, '!','@','#','$','%','^','&','*','(',')','_','+','\b','\t',
    'Q','W','E','R','T','Y','U','I','O','P','{','}','\n', 0,
    'A','S','D','F','G','H','J','K','L',':','"','~', 0, '|',
    'Z','X','C','V','B','N','M','<','>','?', 0, '*', 0, ' ',
    0,0,0,0,0,0,0,0,0,0,0,0,0, '0',0,0,0,0,0,0,0,0,0,0,0,0,0,
    0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0
};

void keyboard_handler(struct regs *r)
{
    (void)r;
    const unsigned char scancode = inb(0x60);

    /* Break code */
    if (scancode & 0x80)
    {
        const unsigned char code = scancode & 0x7F;
        if (code == 0x2A || code == 0x36)
            shift_pressed = 0;
        else if (code == 0x1D)
            ctrl_pressed = 0;
        else if (code == 0x38)
            alt_pressed = 0;
        return;
    }

    /* Modifiers */
    if (scancode == 0x2A || scancode == 0x36)
    {
        shift_pressed = 1;
        return;
    }
    if (scancode == 0x1D)
    {
        ctrl_pressed = 1;
        return;
    }
    if (scancode == 0x38)
    {
        alt_pressed = 1;
        return;
    }
    if (scancode == 0x3A)
    {
        caps_lock = !caps_lock;
        return;
    }

    char ascii = shift_pressed ? kbd_us_map_shift[scancode] : kbd_us_map[scancode];
    if (ascii == 0)
        return;

    /* Caps lock affects letters only */
    if (caps_lock && ascii >= 'a' && ascii <= 'z')
        ascii -= 32;
    else if (caps_lock && ascii >= 'A' && ascii <= 'Z')
        ascii += 32;

    /* Ctrl+letter -> control code */
    if (ctrl_pressed && ((ascii >= 'a' && ascii <= 'z') || (ascii >= 'A' && ascii <= 'Z')))
    {
        char lower = (ascii >= 'A' && ascii <= 'Z') ? (char)(ascii + 32) : ascii;
        ascii = (char)(lower - 'a' + 1);
    }

    /* Alt is recorded but not translated; combinations can be extended here. */
    (void)alt_pressed;

    kbd_putc(ascii);
}

int keyboard_has_data(void)
{
    uint32_t flags;
    spin_lock_irqsave(&kbd_lock, &flags);
    const int has = kbd_buffer_head != kbd_buffer_tail;
    spin_unlock_irqrestore(&kbd_lock, flags);
    return has;
}

char keyboard_read_char(void)
{
    return kbd_getchar();
}