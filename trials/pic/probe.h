#ifndef PROBE_H
#define PROBE_H

int sys_write(int fd, const void *buf, unsigned len);

void print(const char *s);
void print_hex(unsigned v);
void print_dec(long long v);

extern int shared_counter;
extern const char *const shared_names[3];
int shared_bump(void);

#endif
