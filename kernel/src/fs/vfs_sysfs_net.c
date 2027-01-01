/* /sys/class/net: сетевые интерфейсы по стандарту Linux (упрощённо).
 *
 *   class/net/eth<N>/   N - порядковый номер в списке интерфейсов lwIP
 *       address    MAC в формате xx:xx:xx:xx:xx:xx
 *       mtu        размер MTU
 *       operstate  up / down (интерфейс поднят и есть линк)
 *       carrier    1 / 0 (линк поднят)
 *       type       1 (Ethernet)
 *       ifindex    номер интерфейса (netif_get_index)
 *
 * В ctx передаётся указатель на struct netif, но перед каждым обращением он
 * сверяется со списком netif_list: если интерфейс исчез, файлы пустые. */

#include <fs/vfs_virt.h>
#include <lwip/netif.h>
#include <stdio.h>
#include <stdint.h>
#include <stddef.h>

/* Интерфейс, если он ещё есть в netif_list, иначе NULL. */
static const struct netif *net_valid(void *ctx)
{
    const struct netif *want = (const struct netif *)ctx;
    for (const struct netif *n = netif_list; n; n = n->next)
        if (n == want)
            return n;
    return NULL;
}

static void gen_address(struct vfs_virt_out *o, void *ctx)
{
    const struct netif *n = net_valid(ctx);
    if (!n || n->hwaddr_len < 6)
        return;
    vfs_virt_printf(o, "%02x:%02x:%02x:%02x:%02x:%02x\n", n->hwaddr[0], n->hwaddr[1],
                    n->hwaddr[2], n->hwaddr[3], n->hwaddr[4], n->hwaddr[5]);
}

static void gen_mtu(struct vfs_virt_out *o, void *ctx)
{
    const struct netif *n = net_valid(ctx);
    if (n)
        vfs_virt_printf(o, "%u\n", (unsigned)n->mtu);
}

static void gen_operstate(struct vfs_virt_out *o, void *ctx)
{
    const struct netif *n = net_valid(ctx);
    if (n)
        vfs_virt_puts(o, (netif_is_up(n) && netif_is_link_up(n)) ? "up\n" : "down\n");
}

static void gen_carrier(struct vfs_virt_out *o, void *ctx)
{
    const struct netif *n = net_valid(ctx);
    if (n)
        vfs_virt_printf(o, "%d\n", netif_is_link_up(n) ? 1 : 0);
}

static void gen_type(struct vfs_virt_out *o, void *ctx)
{
    (void)ctx;
    vfs_virt_puts(o, "1\n"); /* ARPHRD_ETHER */
}

static void gen_ifindex(struct vfs_virt_out *o, void *ctx)
{
    const struct netif *n = net_valid(ctx);
    if (n)
        vfs_virt_printf(o, "%u\n", (unsigned)netif_get_index(n));
}

static void net_if_list(struct vfs_virt_lister *l, void *ctx)
{
    vfs_virt_emit_file(l, "address", gen_address, ctx);
    vfs_virt_emit_file(l, "mtu", gen_mtu, ctx);
    vfs_virt_emit_file(l, "operstate", gen_operstate, ctx);
    vfs_virt_emit_file(l, "carrier", gen_carrier, ctx);
    vfs_virt_emit_file(l, "type", gen_type, ctx);
    vfs_virt_emit_file(l, "ifindex", gen_ifindex, ctx);
}

static void net_class_list(struct vfs_virt_lister *l, void *ctx)
{
    struct netif *n;
    unsigned idx = 0;
    (void)ctx;
    for (n = netif_list; n; n = n->next, idx++) {
        char name[16];
        snprintf(name, sizeof(name), "eth%u", idx);
        vfs_virt_emit_dir(l, name, net_if_list, n);
    }
}

void vfs_sysfs_net_register(void)
{
    vfs_virt_dir(VIRT_FS_SYS, "class/net", net_class_list, NULL);
}
