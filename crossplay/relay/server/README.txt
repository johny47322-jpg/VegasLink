VegasLink relay - cloud server package
======================================

What's here
  vegaslink_relay   the relay, ready to run on 64-bit Intel/AMD Linux servers
  src/              its source, which install.sh builds on other servers (ARM)
  install.sh        installs it as a service and prints the settings for the console and PCs

Install (on the server, as root)
  tar xzf vegaslink-relay-server.tar.gz
  cd vegaslink-relay-server
  sudo sh install.sh

  The first run makes up a key and a host secret and keeps them in /etc/vegaslink-relay.conf.
  Running it again (with a newer package) updates the program and keeps them.

Firewall
  The relay uses UDP port 31000. install.sh opens it in the server's own firewall (ufw,
  firewalld or Oracle's iptables rules). If your provider has a firewall in its website
  (DigitalOcean Cloud Firewalls, AWS/Lightsail, Oracle security lists...), allow
  UDP 31000 from anywhere there too.

Day to day
  status:          systemctl status vegaslink-relay
  live log:        journalctl -u vegaslink-relay -f
  activity log:    /var/lib/vegaslink/vegaslink_relay.log
  restart:         sudo systemctl restart vegaslink-relay
  your settings:   sudo cat /etc/vegaslink-relay.conf
  new key/secret:  edit that file, then restart (and update the console and PCs)
  remove:          sudo systemctl disable --now vegaslink-relay
                   sudo rm /etc/systemd/system/vegaslink-relay.service /etc/vegaslink-relay.conf
