#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/net/net_if.h>
#include <zephyr/net/net_event.h>
#include <zephyr/net/wifi_mgmt.h>
#include <zephyr/net/socket.h>
#include <stdio.h>
#include <string.h>

/* ---- CHANGE THESE 2 LINES ---- */
#define WIFI_SSID  "Jacinth"
#define WIFI_PASS  "nakong123"
/* ------------------------------ */

#define HTTP_PORT  80

/* The IR pin comes from app.overlay (GPIO 4) */
static const struct gpio_dt_spec ir =
	GPIO_DT_SPEC_GET(DT_PATH(zephyr_user), ir_gpios);

static struct gpio_callback ir_cb;
static struct net_mgmt_event_callback wifi_cb;   /* Wi-Fi events */
static struct net_mgmt_event_callback ip_cb;     /* IP address events */

/* A flag: the network event gives it when we have an IP address */
K_SEM_DEFINE(net_ready, 0, 1);

/* A counter the interrupt adds to (atomic = safe to share between parts) */
static atomic_t obstacle_count;

/* Interrupt: runs the moment the IR pin changes */
static void ir_isr(const struct device *dev, struct gpio_callback *cb,
		   uint32_t pins)
{
	if (gpio_pin_get_dt(&ir) == 1) {      /* 1 = obstacle appeared */
		atomic_inc(&obstacle_count);
	}
}

/* Network events: Wi-Fi joined, IP address received */
static void net_event_handler(struct net_mgmt_event_callback *cb,
			      uint64_t event, struct net_if *iface)
{
	if (event == NET_EVENT_WIFI_CONNECT_RESULT) {
		const struct wifi_status *st = cb->info;

		if (st->status) {
			printk("Wi-Fi failed (code %d). Check name/password.\n",
			       st->status);
		} else {
			printk("Wi-Fi joined. Waiting for IP address...\n");
		}
	} else if (event == NET_EVENT_IPV4_ADDR_ADD) {
		printk("Got an IP address.\n");
		k_sem_give(&net_ready);
	}
}

static void wifi_connect(void)
{
	struct net_if *iface = net_if_get_default();
	struct wifi_connect_req_params params = {
		.ssid        = (const uint8_t *)WIFI_SSID,
		.ssid_length = strlen(WIFI_SSID),
		.psk         = (const uint8_t *)WIFI_PASS,
		.psk_length  = strlen(WIFI_PASS),
		.security    = WIFI_SECURITY_TYPE_PSK,
		.channel     = WIFI_CHANNEL_ANY,
		.band        = WIFI_FREQ_BAND_2_4_GHZ,
	};

	/* One callback per kind of event (Zephyr cannot mix them in one) */
	net_mgmt_init_event_callback(&wifi_cb, net_event_handler,
				     NET_EVENT_WIFI_CONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);
	net_mgmt_init_event_callback(&ip_cb, net_event_handler,
				     NET_EVENT_IPV4_ADDR_ADD);
	net_mgmt_add_event_callback(&ip_cb);

	k_sleep(K_SECONDS(2));   /* give the Wi-Fi chip time to start */

	int ret = net_mgmt(NET_REQUEST_WIFI_CONNECT, iface, &params,
			   sizeof(params));

	printk("Wi-Fi connect request sent (result %d)\n", ret);
	if (ret) {
		printk("Could not start Wi-Fi connection\n");
	}
}

/* Send a whole buffer (send() may send only part of it) */
static void send_all(int sock, const char *buf, int len)
{
	while (len > 0) {
		int n = zsock_send(sock, buf, len, 0);

		if (n <= 0) {
			return;
		}
		buf += n;
		len -= n;
	}
}

/* Answer one browser request with the web page */
static void serve_page(int client)
{
	char request[128];
	char body[640];
	char head[160];
	int obstacle;
	int blen;
	int hlen;

	/* Read (and ignore) what the browser asked for */
	zsock_recv(client, request, sizeof(request), 0);

	obstacle = (gpio_pin_get_dt(&ir) == 1);

	blen = snprintf(body, sizeof(body),
		"<!DOCTYPE html><html><head><meta charset=\"utf-8\">"
		"<meta http-equiv=\"refresh\" content=\"1\">"
		"<title>IR Sensor</title></head>"
		"<body style=\"font-family:sans-serif;text-align:center;"
		"margin-top:60px\">"
		"<h1>IR Obstacle Sensor (Zephyr)</h1>"
		"<h2 style=\"color:%s\">%s</h2>"
		"<p>Obstacles seen so far: %d</p>"
		"</body></html>",
		obstacle ? "red" : "green",
		obstacle ? "OBSTACLE DETECTED" : "Clear",
		(int)atomic_get(&obstacle_count));

	hlen = snprintf(head, sizeof(head),
		"HTTP/1.1 200 OK\r\n"
		"Content-Type: text/html\r\n"
		"Content-Length: %d\r\n"
		"Connection: close\r\n\r\n", blen);

	send_all(client, head, hlen);
	send_all(client, body, blen);
}

int main(void)
{
	printk("\nIR web server starting...\n");
	printk("Wi-Fi name set in main.c: \"%s\"\n", WIFI_SSID);

	/* 1. Set up the IR pin with an interrupt on every change */
	if (!gpio_is_ready_dt(&ir)) {
		printk("IR pin is not ready\n");
		return 0;
	}
	gpio_pin_configure_dt(&ir, GPIO_INPUT);
	gpio_init_callback(&ir_cb, ir_isr, BIT(ir.pin));
	gpio_add_callback(ir.port, &ir_cb);
	gpio_pin_interrupt_configure_dt(&ir, GPIO_INT_EDGE_BOTH);

	/* 2. Join Wi-Fi and wait for an IP address */
	wifi_connect();
	while (k_sem_take(&net_ready, K_SECONDS(2)) != 0) {
		/* Backup check: do we already have an IP address? */
		if (net_if_ipv4_get_global_addr(net_if_get_default(),
						NET_ADDR_PREFERRED)) {
			break;
		}
		printk("Waiting for Wi-Fi + IP... check the name, "
		       "password and that it is 2.4 GHz\n");
	}

	/* 3. Show the address to type in the browser */
	struct in_addr *addr = net_if_ipv4_get_global_addr(
		net_if_get_default(), NET_ADDR_PREFERRED);
	char ip[NET_IPV4_ADDR_LEN];

	if (addr) {
		zsock_inet_ntop(AF_INET, addr, ip, sizeof(ip));
		printk("Open this in your browser: http://%s/\n", ip);
	}

	/* 4. Start the web server (a TCP socket on port 80) */
	int server = zsock_socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
	struct sockaddr_in bind_addr = {
		.sin_family = AF_INET,
		.sin_port   = htons(HTTP_PORT),
	};

	if (server < 0 ||
	    zsock_bind(server, (struct sockaddr *)&bind_addr,
		       sizeof(bind_addr)) < 0 ||
	    zsock_listen(server, 2) < 0) {
		printk("Could not start the web server\n");
		return 0;
	}

	/* 5. Forever: wait for a browser, send the page, hang up */
	while (1) {
		int client = zsock_accept(server, NULL, NULL);

		if (client < 0) {
			continue;
		}
		serve_page(client);
		zsock_close(client);
	}
	return 0;
}